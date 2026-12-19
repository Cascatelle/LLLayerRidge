[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.Compression
$bin = Join-Path (Split-Path -Parent $PSScriptRoot) 'bin'
$package = Join-Path $bin 'LLLayerRidge'
$manifest = Get-Content -LiteralPath (Join-Path $package 'manifest.json') -Raw -Encoding UTF8 | ConvertFrom-Json
if ($manifest.name -cne 'LLLayerRidge' -or $manifest.entry -cne 'lllayerridge.dll' -or
    $manifest.version -notmatch '^\d+\.\d+\.\d+(-[0-9A-Za-z.-]+)?$') {
    throw "Expected a built LLLayerRidge manifest in $package"
}
$destination = Join-Path $bin "LLLayerRidge-$($manifest.version)-Windows-x64.zip"
$temporary = Join-Path $bin ([IO.Path]::GetRandomFileName())
try {
    $file = [IO.File]::Open($temporary, 'CreateNew', 'Write', 'None')
    try {
        $zip = [IO.Compression.ZipArchive]::new($file, 'Create', $true)
        try {
            $files = [ordered]@{
                'manifest.json' = (Join-Path $package 'manifest.json')
                $manifest.entry = (Join-Path $package $manifest.entry)
            }
            $packRoot = Join-Path (Split-Path -Parent $PSScriptRoot) 'resources/3lr_pause'
            if (!(Test-Path -LiteralPath (Join-Path $packRoot 'manifest.json') -PathType Leaf)) { throw 'Missing native pause resource pack' }
            foreach ($asset in (Get-ChildItem -LiteralPath $packRoot -File -Recurse | Sort-Object FullName)) {
                $relative = $asset.FullName.Substring($packRoot.Length + 1).Replace('\', '/')
                $files["resource_packs/3lr_pause/$relative"] = $asset.FullName
            }
            foreach ($name in $files.Keys) {
                $entry = $zip.CreateEntry($name, 'Optimal')
                $entry.LastWriteTime = [DateTimeOffset]::new(2000, 1, 1, 0, 0, 0, [TimeSpan]::Zero)
                $source = [IO.File]::OpenRead($files[$name])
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
