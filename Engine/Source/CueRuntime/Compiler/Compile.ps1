#requires -Version 7.4
param(
    [Parameter(Mandatory)][string]$Source,
    [Parameter(Mandatory)][string]$Output,
    [Parameter(Mandatory)][string]$TypeId,
    [Parameter(Mandatory)][string]$Registration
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
    Add-Type -LiteralPath (Join-Path $PSScriptRoot 'Compiler.cs') -ReferencedAssemblies $references -CompilerOptions '/nowarn:1701'
    $inputPath = (Resolve-Path -LiteralPath $Source).ProviderPath
    $outputPath = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Output)
    [CueRuntime.Compiler]::Compile($inputPath, $outputPath, $TypeId, $Registration, (Join-Path $PSScriptRoot 'Contract.cs'))
} catch {
    [Console]::Error.WriteLine($_.Exception.GetBaseException().Message)
    exit 1
}
