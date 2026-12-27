param([Parameter(Mandatory)][string]$File)
$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)

# テスト出力に含まれる任意の文字列はログに残し、結果の判定には XML の要素だけを使う
$settings = [System.Xml.XmlReaderSettings]::new()
$settings.DtdProcessing = [System.Xml.DtdProcessing]::Prohibit
$settings.XmlResolver = $null
$reader = [System.Xml.XmlReader]::Create($File, $settings)
try
{
    $report = [System.Xml.XmlDocument]::new()
    $report.Load($reader)
}
finally
{
    $reader.Dispose()
}
$cases = @(foreach ($test in $report.SelectNodes('/testsuite/testcase'))
{
    $status = if ($test.SelectSingleNode('failure|error')) { 'failed' }
        elseif ($test.SelectSingleNode('skipped') -or $test.GetAttribute('status') -ne 'run') { 'skipped' }
        else { 'passed' }
    [pscustomobject]@{
        name = $test.GetAttribute('name')
        status = $status
        seconds = [double]::Parse($test.GetAttribute('time'), [Globalization.CultureInfo]::InvariantCulture)
    }
})
ConvertTo-Json -InputObject $cases -Compress
