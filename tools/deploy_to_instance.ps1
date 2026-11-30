[CmdletBinding(SupportsShouldProcess)]
param(
    [Parameter(Mandatory)]
    [string]$InstanceDir,

    [switch]$IncludePdb
)

$ErrorActionPreference = 'Stop'
$instance = Get-Item -LiteralPath $InstanceDir
if (-not $instance.PSIsContainer -or ($instance.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
    throw "InstanceDir must be an existing directory: $InstanceDir"
}

$package = Join-Path (Split-Path -Parent $PSScriptRoot) 'bin\HorizonBedrock'
$manifest = Get-Content -LiteralPath (Join-Path $package 'manifest.json') -Encoding UTF8 -Raw | ConvertFrom-Json
if ($manifest.name -cne 'HorizonBedrock' -or $manifest.entry -cne 'horizon_bedrock.dll' -or
    $manifest.type -cne 'native' -or $manifest.platform -cne 'client' -or $manifest.version -notmatch '^\d+\.\d+\.\d+$') {
    throw "Build the HorizonBedrock client before deploying. Package: $package"
}

$names = @('horizon_bedrock.dll', 'manifest.json')
if ($IncludePdb) {
    $names += 'horizon_bedrock.pdb'
}
foreach ($name in $names) {
    if (-not (Test-Path -LiteralPath (Join-Path $package $name) -PathType Leaf)) {
        throw "Missing package file: $name"
    }
}

$mods = Join-Path $instance.FullName 'mods'
$destination = Join-Path $mods 'HorizonBedrock'
foreach ($path in @($mods, $destination)) {
    if (Test-Path -LiteralPath $path) {
        $directory = Get-Item -LiteralPath $path -Force
        if (-not $directory.PSIsContainer -or ($directory.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            throw "Deployment path must be a regular directory: $path"
        }
    }
}
foreach ($name in $names) {
    $path = Join-Path $destination $name
    if (Test-Path -LiteralPath $path) {
        $file = Get-Item -LiteralPath $path -Force
        if ($file.PSIsContainer -or ($file.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            throw "Deployment path must be a regular file: $path"
        }
    }
}

if ($PSCmdlet.ShouldProcess($destination, "Copy HorizonBedrock $($manifest.version)")) {
    [IO.Directory]::CreateDirectory($destination) | Out-Null
    foreach ($name in $names) {
        Copy-Item -LiteralPath (Join-Path $package $name) -Destination (Join-Path $destination $name) -Force
    }
    Write-Output "Deployed HorizonBedrock $($manifest.version) to $destination"
}
