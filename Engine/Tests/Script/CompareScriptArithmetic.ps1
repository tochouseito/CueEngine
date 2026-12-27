param([Parameter(Mandatory)][string]$Native)
$ErrorActionPreference = 'Stop'

# .NET で実行するのはこの固定のテストだけ。プロジェクトのゲームコードは受け取らない
Add-Type -LiteralPath @(
    (Join-Path $PSScriptRoot '../../Source/CueRuntime/Compiler/Contract.cs'),
    (Join-Path $PSScriptRoot 'ScriptArithmetic.cs')
)
$instance = [ScriptArithmetic]::new()
$expected = foreach ($name in 'Update', 'OnEnable', 'OnDisable')
{
    $method = [ScriptArithmetic].GetMethod($name, [Reflection.BindingFlags]'NonPublic,Instance')
    try
    {
        [void]$method.Invoke($instance, $null)
        'Success'
    }
    catch
    {
        $_.Exception.GetBaseException().GetType().Name
    }
}
$lines = @(& $Native)
$actual = @($lines | Where-Object { !$_.StartsWith('  at ') })
$frames = @($lines | Where-Object { $_.StartsWith('  at ') })
if ($LASTEXITCODE -ne 0 -or ($expected -join ',') -ne 'Success,DivideByZeroException,OverflowException' -or
    $actual.Count -ne $expected.Count -or $frames.Count -ne 2 -or $actual[0] -cne $expected[0])
{
    throw "Script arithmetic mismatch (.NET $expected / C++ $actual)"
}
# 式の場所をソースから求め、生成された C++ の行にずれていないことも照合する
$source = Join-Path $PSScriptRoot 'ScriptArithmetic.cs'
$sites = Select-String -LiteralPath $source -SimpleMatch -Pattern 'MathF.Max(1 / divisor', 'minimum /= minusOne'
if ($sites.Count -ne 2)
{
    throw "Unexpected division sites in $source"
}
for ($i = 1; $i -lt $expected.Count; ++$i)
{
    $message = "ScriptArithmetic.cs($($sites[$i - 1].LineNumber)): $($expected[$i])"
    if ($actual[$i] -cne $message)
    {
        throw "Expected $message, got $($actual[$i])"
    }
    $callback = @('OnEnable', 'OnDisable')[$i - 1]
    $frame = "  at test.Arithmetic.$callback ScriptArithmetic.cs($($sites[$i - 1].LineNumber))"
    if ($frames[$i - 1] -cne $frame)
    {
        throw "Expected $frame, got $($frames[$i - 1])"
    }
}
