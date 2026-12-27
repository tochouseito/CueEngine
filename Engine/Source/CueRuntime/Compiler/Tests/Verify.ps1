#requires -Version 7.4
$ErrorActionPreference = 'Stop'
$compiler = Split-Path $PSScriptRoot -Parent
$contract = Join-Path $compiler 'Contract.cs'
$temporary = [IO.Directory]::CreateTempSubdirectory('CueRuntime-').FullName
$generated = Join-Path $temporary 'Behaviour.cpp'
$source = Join-Path $temporary '動作確認.cs'

function Assert-CompilerRejects([string]$Body, [string]$Expected, [string]$Registration = 'TestBehaviour') {
    $before = [IO.File]::ReadAllText($generated)
    [IO.File]::WriteAllText($source, $Body)
    try {
        [CueRuntime.Compiler]::Compile($source, $generated, 'game.Test', $Registration, $contract)
        throw "Unexpected success"
    } catch {
        $diagnostic = $_.Exception.GetBaseException().Message
        if ($diagnostic -notmatch $Expected -or $diagnostic -notmatch '動作確認\.cs\(\d+,\d+\): error') {
            throw "Unexpected diagnostic $diagnostic"
        }
    }
    if ([IO.File]::ReadAllText($generated) -cne $before) {
        throw 'Failed compilation changed previous output'
    }
}

try {
    & (Join-Path $compiler 'Compile.ps1') -Source (Join-Path $PSScriptRoot 'RotateCube.cs') -Output $generated -TypeId 'sample.RotateCube' -Registration RotateCubeBehaviour
    $result = [IO.File]::ReadAllText($generated)
    foreach ($fragment in 'CUE_DEFINE_SCRIPT(RotateCubeBehaviour,', '"sample.RotateCube", "Rotate Cube", 2', 'CUE_PROPERTY("speed"', 'transform.rotate.y +=', 'transform.translate(', 'readInput().is_down(', 'pose.position = m_spawn', '#line 40 "') {
        if (!$result.Contains($fragment)) {
            throw "Missing generated code $fragment"
        }
    }
    if ([regex]::Matches($result, 'require\(input\(\)\)').Count -ne 1) {
        throw 'Repeated input bridge calls'
    }
    if ($result.Contains('ManagedState') -or $result.Contains('ManagedHeap')) {
        throw 'Unexpected heap for value-only scripts'
    }
    [CueRuntime.Compiler]::Compile((Join-Path $PSScriptRoot 'References.cs'), $generated, 'test.References', 'References', $contract)
    $references = [IO.File]::ReadAllText($generated)
    foreach ($fragment in 'ManagedStateHeap::Scope', 'std::array<cue::ManagedRef, 2>', 'm_cueStates.get(',
                          'm_cueStates.references_changed()', 'm_cueStates.same(') {
        if (!$references.Contains($fragment)) {
            throw "Missing state operation $fragment"
        }
    }

    # OnDisable を宣言しない Behaviour も、停止時に空き Page を返すコードを一度だけ生成する
    $implicit = [IO.File]::ReadAllText((Join-Path $PSScriptRoot 'References.cs')).Replace('protected override void OnDisable()', 'private void Detach()')
    [IO.File]::WriteAllText($source, $implicit)
    [CueRuntime.Compiler]::Compile($source, $generated, 'test.References', 'References', $contract)
    foreach ($code in $references, [IO.File]::ReadAllText($generated)) {
        if ([regex]::Matches($code, 'void on_disable\(\) override').Count -ne 1 -or
            [regex]::Matches($code, 'stateScope\(m_cueStates, m_cueRoots, true, managed_page_queue\(\)\)').Count -ne 1) {
            throw 'Expected exactly one disable scope'
        }
    }

    $valid = @'
using Cue;
using System;

[Script("game.Test", "試験", 1)]
public sealed class TestBehaviour : Behaviour
{
    [Property("weight", "重み", 0, 1)]
    private float weight = 0.5f;
    protected override void Start() { SetMainCamera("Camera"); }
    protected override void Update()
    {
        if (weight > 0f) { Transform.Scale.Y *= weight; }
        else { throw new Exception("invalid weight"); }
    }
}
'@
    [IO.File]::WriteAllText($source, $valid)
    [CueRuntime.Compiler]::Compile($source, $generated, 'game.Test', 'TestBehaviour', $contract)
    $cpp = [IO.File]::ReadAllText($generated)
    if (!$cpp.Contains('動作確認.cs(13): ') -or !$cpp.Contains('"試験"') -or !$cpp.Contains('transform.scale.y *= m_weight')) {
        throw 'Source mapping or UTF-8 failure'
    }
    Assert-CompilerRejects ($valid.Replace('0.5f;', '0.5f')) 'CS1002'
    Assert-CompilerRejects ($valid.Replace('weight >', 'unknown >')) 'CS0103'
    Assert-CompilerRejects ($valid.Replace('0.5f;', '2f;')) 'CUE281'
    Assert-CompilerRejects ($valid.Replace('game.Test', 'game.Other')) 'CUE281'
    Assert-CompilerRejects $valid 'CUE281' Other
    Assert-CompilerRejects ($valid.Replace('Transform.Scale.Y *= weight;', 'while (true) {}')) 'CUE281'
    Assert-CompilerRejects ($valid.Replace('Transform.Scale.Y *= weight;', 'System.GC.Collect();')) 'CUE281'
    Assert-CompilerRejects ($valid.Replace('Transform.Scale.Y *= weight;', 'Transform.Rotate.Z = weight;')) 'CUE281'
    Assert-CompilerRejects ($valid.Replace('private float weight', '[Property("weight", "two")] private float weight')) 'CS0579'
    Assert-CompilerRejects ($valid.Replace('protected override void Start', '[Property("weight", "two")] private float other = 1f; protected override void Start')) 'CUE281'
    Assert-CompilerRejects ("#line 10 'source'" + [Environment]::NewLine + $valid) 'CUE281'
    $native = @'
using Cue;
[Script("game.Test", "Native fixture", 2)]
[NativeBase("Native/Counter.h", "game::CounterState")]
public sealed class TestBehaviour : Behaviour
{
    [Property("scene", "Scene")] private SceneRef scene;
    [NativeCall("load")] private extern bool Load(SceneRef target);
    protected override void Update()
    {
        if (!Load(scene)) { Report(2, "load failed"); }
    }
}
'@
    [IO.File]::WriteAllText($source, $native)
    [CueRuntime.Compiler]::Compile($source, $generated, 'game.Test', 'TestBehaviour', $contract)
    $cpp = [IO.File]::ReadAllText($generated)
    foreach ($fragment in '#include "Native/Counter.h"', 'cueRegistration.type = &typeid(::game::CounterState);',
                          'NativeSignature<bool, cue::ScriptSceneRef>::accepts(', 'NativeOwner::load(a_target)') {
        if (!$cpp.Contains($fragment)) {
            throw "Missing native call $fragment"
        }
    }
    Assert-CompilerRejects ($native.Replace('Native/Counter.h', 'Native/../Counter.h')) 'CUE281'
    Assert-CompilerRejects ($native.Replace('Native/Counter.h', 'C:/Native/Counter.h')) 'CUE281'
    Assert-CompilerRejects ($native.Replace('game::CounterState', 'game::CounterState{};')) 'CUE281'
    Assert-CompilerRejects ($native.Replace('NativeCall("load")', 'NativeCall("load()")')) 'CUE281'
    Assert-CompilerRejects ($native.Replace('NativeCall("load")', 'NativeCall("update")')) 'CUE281'
    Assert-CompilerRejects ($native.Replace('[NativeBase("Native/Counter.h", "game::CounterState")]', '')) 'CUE281'
    Assert-CompilerRejects ($native.Replace('private extern', 'private static extern')) 'CUE281'
    Assert-CompilerRejects ($native.Replace('SceneRef', 'TableRef<int>')) 'CUE281'
    Assert-CompilerRejects ($native.Replace('SceneRef', 'int')) 'CUE281'
    Assert-CompilerRejects ($native.Replace('SceneRef', 'State')) 'CUE281'
    Assert-CompilerRejects ($native.Replace('[Property("scene", "Scene")]', '').Replace('SceneRef', 'State')) 'CUE281'
    [IO.File]::WriteAllText($source, $valid)
    [IO.File]::WriteAllText($generated, 'hand written')
    try {
        [CueRuntime.Compiler]::Compile($source, $generated, 'game.Test', 'TestBehaviour', $contract)
        throw 'Overwritten source'
    } catch {
        if (!$_.Exception.GetBaseException().Message.Contains('non-generated')) {
            throw
        }
    }
    if ([IO.File]::ReadAllText($generated) -cne 'hand written') {
        throw 'Manual source changed'
    }
    Write-Output 'PASS CueRuntime.Compiler (5 valid, 22 diagnostics, overwrite refusal)'
} finally {
    foreach ($file in $generated, $source) {
        if ([IO.File]::Exists($file)) {
            [IO.File]::Delete($file)
        }
    }
    [IO.Directory]::Delete($temporary)
}
