param([Parameter(Mandatory)][string]$SdkFeed)
$ErrorActionPreference = 'Stop'
$feed = (Resolve-Path -LiteralPath $SdkFeed).Path
$locator = Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) 'Microsoft Visual Studio\Installer\vswhere.exe'
[string[]]$arguments = @('-latest','-products','*','-requires','Microsoft.VisualStudio.Component.VC.Tools.x86.x64','-find','MSBuild\**\Bin\MSBuild.exe')
$tools = & $locator @arguments
if ($LASTEXITCODE -ne 0 -or !$tools) { throw 'MSBuild with C++ required' }
$msbuild = @($tools)[0]
foreach ($folder in @('gkms-physics-fix','gkms-text-spacing')) {
    $root = Join-Path $PSScriptRoot $folder
    $metadata = Join-Path $root 'plugin.json'
    $manifest = Get-Content -LiteralPath $metadata -Raw | ConvertFrom-Json
    $project = Join-Path $root ([IO.Path]::ChangeExtension($manifest.assembly,'csproj'))
    $build = Join-Path $root 'build'
    [string[]]$files = @($metadata, (Join-Path $root 'LICENSE'))
    if ($folder -eq 'gkms-physics-fix') {
        [string[]]$arguments = @((Join-Path $root 'Swing.vcxproj'),'/t:Rebuild','/p:Configuration=Release','/p:Platform=x64','/nologo','/v:minimal')
        & $msbuild @arguments
        if ($LASTEXITCODE -ne 0) { throw 'Native physics build failed' }
        $files += @((Join-Path $build 'native\PM.Swing.dll'),(Join-Path $root 'MinHook-LICENSE.txt'))
    }
    [string[]]$arguments = @('build',$project,'-c','Release','--no-incremental',"-p:SdkFeed=$feed",'-v:minimal')
    & dotnet @arguments
    if ($LASTEXITCODE -ne 0) { throw "$folder build failed" }
    $files += Join-Path (Join-Path $root 'bin\Release\net6.0') $manifest.assembly
    $zip = Join-Path $build "$($manifest.id)-$($manifest.version).zip"
    Compress-Archive -LiteralPath $files -DestinationPath $zip -Force
    Write-Output $zip
}
