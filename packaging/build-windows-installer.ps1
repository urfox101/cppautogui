[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [ValidatePattern('\A(?:0|[1-9][0-9]{0,4})\.(?:0|[1-9][0-9]{0,4})\.(?:0|[1-9][0-9]{0,4})\z')]
    [string] $Version,

    [string] $OutputDirectory = (Join-Path $PSScriptRoot '..\dist'),
    [string] $DistributionRoot = (Join-Path $PSScriptRoot '..'),
    [string] $CompilerPath
)

$ErrorActionPreference = 'Stop'

foreach ($versionComponent in ($Version -split '\.')) {
    if ([int] $versionComponent -gt 65535) {
        throw 'Every version component must be between 0 and 65535.'
    }
}

$distributionPath = (Resolve-Path -LiteralPath $DistributionRoot).ProviderPath
$requiredFiles = @(
    'windows-x86_64\cppautogui-control.exe',
    'windows-x86_64\cheat_sheet.exe',
    'windows-x86_64\libautogui.a',
    'include\autogui\autogui.hpp',
    'README.md',
    'LICENSE.txt',
    'THIRD-PARTY-NOTICES.txt'
)
foreach ($relativePath in $requiredFiles) {
    $packageFile = Join-Path $distributionPath $relativePath
    if (-not (Test-Path -LiteralPath $packageFile -PathType Leaf)) {
        throw "Missing installer input '$packageFile'. Pass the staged release folder to -DistributionRoot."
    }
}

$cliPath = Join-Path $distributionPath 'windows-x86_64\cppautogui-control.exe'
$cliVersion = & $cliPath --version
if ($LASTEXITCODE -ne 0 -or $cliVersion -ne "cppautogui-control $Version") {
    throw "Installer version $Version does not match the staged CLI at '$cliPath' ($cliVersion)."
}

if (-not $CompilerPath) {
    $compiler = Get-Command ISCC.exe -CommandType Application -ErrorAction SilentlyContinue
    if ($compiler) {
        $CompilerPath = $compiler.Source
    } else {
        $installDirs = @()
        if ($env:LOCALAPPDATA) {
            $installDirs += Join-Path $env:LOCALAPPDATA 'Programs\Inno Setup 6'
        }
        foreach ($programFiles in @(${env:ProgramFiles(x86)}, $env:ProgramFiles)) {
            if ($programFiles) {
                $installDirs += Join-Path $programFiles 'Inno Setup 6'
            }
        }
        $CompilerPath = $installDirs | ForEach-Object { Join-Path $_ 'ISCC.exe' } |
            Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
    }
}
if (-not $CompilerPath -or -not (Test-Path -LiteralPath $CompilerPath -PathType Leaf)) {
    throw 'Inno Setup 6.3 or later is required. Pass its ISCC.exe to -CompilerPath.'
}
$CompilerPath = (Resolve-Path -LiteralPath $CompilerPath).ProviderPath

$outputPath = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputDirectory)
$null = [System.IO.Directory]::CreateDirectory($outputPath)
$definitionPath = Join-Path $PSScriptRoot 'cppautogui.iss'
& $CompilerPath "/DPackageVersion=$Version" "/DDistributionRoot=$distributionPath" "/O$outputPath" $definitionPath | Out-Host
if ($LASTEXITCODE -ne 0) {
    throw "Inno Setup compilation failed (exit $LASTEXITCODE)."
}

$installerPath = Join-Path $outputPath "cppautogui-v$Version-windows-x86_64-setup.exe"
Get-Item -LiteralPath $installerPath -ErrorAction Stop
