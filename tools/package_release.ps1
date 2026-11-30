[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.Compression
$bin = Join-Path (Split-Path -Parent $PSScriptRoot) 'bin'
$package = Join-Path $bin 'HorizonBedrock'
$manifest = Get-Content -LiteralPath (Join-Path $package 'manifest.json') -Raw -Encoding UTF8 | ConvertFrom-Json
if ($manifest.name -cne 'HorizonBedrock' -or $manifest.entry -cne 'horizon_bedrock.dll' -or
    $manifest.version -notmatch '^\d+\.\d+\.\d+$') {
    throw "Expected a built HorizonBedrock manifest in $package"
}
$destination = Join-Path $bin "HorizonBedrock-$($manifest.version)-Windows-x64.zip"
$temporary = Join-Path $bin ([IO.Path]::GetRandomFileName())
try {
    $file = [IO.File]::Open($temporary, 'CreateNew', 'Write', 'None')
    try {
        $zip = [IO.Compression.ZipArchive]::new($file, 'Create', $true)
        try {
            foreach ($name in @('manifest.json', $manifest.entry)) {
                $entry = $zip.CreateEntry("HorizonBedrock/$name", 'Optimal')
                $entry.LastWriteTime = [DateTimeOffset]::new(2000, 1, 1, 0, 0, 0, [TimeSpan]::Zero)
                $source = [IO.File]::OpenRead((Join-Path $package $name))
                try {
                    $stream = $entry.Open()
                    try { $source.CopyTo($stream) } finally { $stream.Dispose() }
                } finally { $source.Dispose() }
            }
        } finally { $zip.Dispose() }
    } finally { $file.Dispose() }
    if ([IO.File]::Exists($destination)) {
        [IO.File]::Replace($temporary, $destination, [NullString]::Value)
    } else {
        [IO.File]::Move($temporary, $destination)
    }
    Write-Output $destination
} finally {
    if ([IO.File]::Exists($temporary)) { [IO.File]::Delete($temporary) }
}
