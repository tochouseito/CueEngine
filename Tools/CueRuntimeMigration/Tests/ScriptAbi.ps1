# 比較する 2 つの DLL は異なる SDK で作られる。ロード時の互換性は Engine に任せ、
# 検証では各 DLL が指定した SDK の ABI を本当に返したかを別々に確認する
function Get-CueSdkScriptAbi([string]$Sdk) {
    $header = Join-Path $Sdk 'Engine/Source/Script/Public/Script/Abi.h'
    $defines = @(Select-String -LiteralPath $header -CaseSensitive -Pattern '^\s*#define\s+CUE_SCRIPT_ABI_VERSION\s+(\d+)u?\s*$')
    if ($defines.Count -ne 1) {
        throw "Missing or ambiguous Script ABI version: $header"
    }
    return [uint32]$defines[0].Matches[0].Groups[1].Value
}
