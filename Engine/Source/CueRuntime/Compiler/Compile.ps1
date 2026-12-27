#requires -Version 7.4
[CmdletBinding(DefaultParameterSetName='Single')]
param(
    [Parameter(Mandatory, ParameterSetName='Single')][string]$Source,
    [Parameter(Mandatory)][string]$Output,
    [Parameter(Mandatory, ParameterSetName='Single')][string]$TypeId,
    [Parameter(Mandatory, ParameterSetName='Single')][string]$Registration,
    [Parameter(Mandatory, ParameterSetName='Project')][string]$SourceMap,
    [Parameter(ParameterSetName='Project')][switch]$Stamp
)

$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)

try {
    # PowerShell に付属する Roslyn を使用する。ゲームの C# を Add-Type に渡さない
    $references = @(
        (Get-ChildItem -LiteralPath (Join-Path $PSHOME 'ref') -File -Filter '*.dll').FullName
        (Join-Path $PSHOME 'Microsoft.CodeAnalysis.dll')
        (Join-Path $PSHOME 'Microsoft.CodeAnalysis.CSharp.dll')
    )
    # PowerShell 7.7 の付属 Roslyn はホストより 1 世代前の System.Runtime を参照する
    $files = (Get-ChildItem -LiteralPath $PSScriptRoot -File -Filter 'Compiler*.cs' | Sort-Object Name).FullName
    Add-Type -LiteralPath $files -ReferencedAssemblies $references -CompilerOptions '/nowarn:1701'
    $outputPath = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Output)
    $contract = Join-Path $PSScriptRoot 'Contract.cs'
    if ($PSCmdlet.ParameterSetName -eq 'Project')
    {
        $map = (Resolve-Path -LiteralPath $SourceMap).ProviderPath
        [CueRuntime.Compiler]::CompileProject($map, $outputPath, $contract)
        # 日本語や空白を含むパスをバッチへ渡し直さず、生成と同じ Unicode のパスで完了を記録する
        if ($Stamp) {
            [IO.File]::WriteAllText((Join-Path $outputPath 'Scripts.stamp'), '')
        }
    }
    else
    {
        $inputPath = (Resolve-Path -LiteralPath $Source).ProviderPath
        [CueRuntime.Compiler]::Compile($inputPath, $outputPath, $TypeId, $Registration, $contract)
    }
} catch {
    [Console]::Error.WriteLine($_.Exception.GetBaseException().Message)
    exit 1
}
