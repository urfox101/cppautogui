[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [string] $InstallerPath,
    [string] $DistributionRoot = (Join-Path $PSScriptRoot '..'),
    [string] $Version = '0.3.2'
)

$ErrorActionPreference = 'Stop'
$installer = (Resolve-Path -LiteralPath $InstallerPath).ProviderPath
$sourceRoot = (Resolve-Path -LiteralPath $DistributionRoot).ProviderPath
$testRoot = Join-Path ([IO.Path]::GetTempPath()) ('cppautogui-test-' + [guid]::NewGuid().ToString('N'))
$installDirectory = Join-Path $testRoot 'Installed SDK'
$installLog = Join-Path $testRoot 'setup.log'
$uninstallLog = Join-Path $testRoot 'uninstall.log'
$null = New-Item -ItemType Directory -Path $testRoot
$installerSucceeded = $false

$installedFiles = @{
    'bin\cppautogui-control.exe' = 'windows-x86_64\cppautogui-control.exe'
    'bin\cheat_sheet.exe' = 'windows-x86_64\cheat_sheet.exe'
    'lib\libautogui.a' = 'windows-x86_64\libautogui.a'
    'README.md' = 'README.md'
    'LICENSE.txt' = 'LICENSE.txt'
    'THIRD-PARTY-NOTICES.txt' = 'THIRD-PARTY-NOTICES.txt'
}
Get-ChildItem -LiteralPath (Join-Path $sourceRoot 'include\autogui') -Filter '*.hpp' -File -Recurse |
    ForEach-Object {
        $relativePath = [IO.Path]::GetRelativePath($sourceRoot, $_.FullName)
        $installedFiles[$relativePath] = $relativePath
    }

try {
    $process = Start-Process -FilePath $installer -ArgumentList @(
        '/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', '/SP-',
        "/DIR=`"$installDirectory`"", "/LOG=`"$installLog`""
    ) -Wait -PassThru -WindowStyle Hidden
    if ($process.ExitCode -ne 0) { throw "Installer failed (exit $($process.ExitCode))." }
    $installerSucceeded = $true

    foreach ($relativePath in $installedFiles.Keys) {
        $installedFile = Join-Path $installDirectory $relativePath
        $sourceFile = Join-Path $sourceRoot $installedFiles[$relativePath]
        if (-not (Test-Path -LiteralPath $installedFile -PathType Leaf)) {
            throw "Installed payload is missing '$relativePath'."
        }
        if ((Get-FileHash -LiteralPath $installedFile).Hash -ne (Get-FileHash -LiteralPath $sourceFile).Hash) {
            throw "Installed payload differs from the SDK at '$relativePath'."
        }
    }

    python (Join-Path $PSScriptRoot 'sdk_cli_smoke.py') (Join-Path $installDirectory 'bin\cppautogui-control.exe') $Version
    if ($LASTEXITCODE -ne 0) { throw "Installed CLI smoke test failed (exit $LASTEXITCODE)." }
} finally {
    try {
        if (Test-Path -LiteralPath $installDirectory -PathType Container) {
            $uninstaller = @(Get-ChildItem -LiteralPath $installDirectory -Filter 'unins*.exe' -File)
            if ($uninstaller.Count -eq 1) {
                $process = Start-Process -FilePath $uninstaller[0].FullName -ArgumentList @(
                    '/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', "/LOG=`"$uninstallLog`""
                ) -Wait -PassThru -WindowStyle Hidden
                if ($process.ExitCode -ne 0) { throw "Uninstaller failed (exit $($process.ExitCode))." }
                foreach ($relativePath in $installedFiles.Keys) {
                    if (Test-Path -LiteralPath (Join-Path $installDirectory $relativePath)) {
                        throw "Uninstaller retained '$relativePath'."
                    }
                }
            } elseif ($installerSucceeded) {
                throw "Expected one uninstaller in '$installDirectory'."
            }
        }
    } finally {
        foreach ($log in @($installLog, $uninstallLog)) {
            if (Test-Path -LiteralPath $log -PathType Leaf) {
                Get-Content -LiteralPath $log -Tail 15
            }
        }
    }
}

Write-Output 'Windows installer payload, CLI and uninstall passed'
