# Run on a clean, disposable Windows runner. The installer uses the current account.
$ErrorActionPreference = 'Stop'
$install = Join-Path $env:LOCALAPPDATA 'Programs\QuickDrawer'
$data = Join-Path $env:LOCALAPPDATA 'QuickDrawer'
$links = Join-Path $data '快捷方式'
$menu = Join-Path ([Environment]::GetFolderPath('Programs')) '快捷抽屉'
$arp = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\QuickDrawer'
$run = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
$settings = 'HKCU:\Software\QuickDrawer'
$exe = Join-Path $install '快捷抽屉.exe'
$uninstall = Join-Path $install 'Uninstall.exe'
$setup = (Resolve-Path "$PSScriptRoot\..\build\QuickDrawer-Setup.exe").Path
$app = (Resolve-Path "$PSScriptRoot\..\build\QuickDrawer.exe").Path
$command = '"' + $exe + '" --background'

function StartupCommand {
    (Get-ItemProperty -LiteralPath $run -Name QuickDrawer -ErrorAction SilentlyContinue).QuickDrawer
}
if ($env:RUNNER_ENVIRONMENT -ne 'github-hosted' -or (StartupCommand) -or
    (@($install, $data, $menu, $arp, $settings) | Where-Object { Test-Path -LiteralPath $_ })) {
    throw 'Installer tests require an unused, disposable GitHub-hosted Windows profile.'
}
function Check($condition, $message) {
    if (!$condition) { throw $message }
}
function Wait-Until([scriptblock]$condition, $message) {
    $timer = [Diagnostics.Stopwatch]::StartNew()
    do {
        if (& $condition) { return }
        Start-Sleep -Milliseconds 150
    } while ($timer.Elapsed.TotalSeconds -lt 30)
    throw $message
}
function Run-Exe($path, $options = '') {
    $start = @{ FilePath = $path; PassThru = $true }
    if ($options) { $start.ArgumentList = $options }
    $process = Start-Process @start
    Check ($process.WaitForExit(60000)) "Process timed out: $path"
    Check ($process.ExitCode -eq 0) "Process failed: $path ($($process.ExitCode))"
}
function App-Process($path) {
    Get-Process -Name ([IO.Path]::GetFileNameWithoutExtension($path)) -ErrorAction SilentlyContinue |
        Where-Object { $_.Path -eq $path }
}
function Check-Removed {
    Wait-Until { !(Test-Path $arp) -and !(Test-Path $install) -and !(Test-Path $menu) } 'Incomplete uninstall'
    Check (!(App-Process $exe)) 'Installed app is still running'
    Check (!(StartupCommand)) 'Installed startup entry still exists'
}
function Check-Data {
    Check ((Get-FileHash $sample).Hash -eq $sampleHash) 'Shortcut content changed'
    Check ((Get-FileHash $order).Hash -eq $orderHash) 'Layout changed'
}

# The default double-click path opens a new, empty drawer.
Run-Exe $setup
Wait-Until { (Test-Path $links) -and (App-Process $exe) } 'First launch failed'
Check (@(Get-ChildItem -LiteralPath $links -Force).Count -eq 0) 'New drawer contains files'
Check ((Get-FileHash $app).Hash -eq (Get-FileHash $exe).Hash) 'Installed executable differs from the clean build'
Check ((StartupCommand) -eq $command) 'Incorrect login command'
$entry = Get-ItemProperty -LiteralPath $arp
Check ($entry.DisplayVersion -eq (Get-Item $exe).VersionInfo.ProductVersion) 'Incorrect installed version'
Check ($entry.UninstallString -eq ('"' + $uninstall + '"')) 'Incorrect uninstall command'
$shell = New-Object -ComObject WScript.Shell
foreach ($item in @(@('快捷抽屉.lnk', $exe), @('卸载快捷抽屉.lnk', $uninstall))) {
    $link = Join-Path $menu $item[0]
    $present = Test-Path -LiteralPath $link
    $target = $shell.CreateShortcut($link).TargetPath
    if (!$present -or $target -ne $item[1]) {
        Get-ChildItem -LiteralPath ([Environment]::GetFolderPath('Programs')) -Recurse -Filter '*抽屉*' | Select-Object -Expand FullName
        throw "Incorrect Start menu shortcut '$link' (exists=$present; target='$target'; expected='$($item[1])')"
    }
}
$sample = Join-Path $links 'Sample.url'
$order = Join-Path $links '顺序.txt'
Set-Content -LiteralPath $sample -Value @('[InternetShortcut]', 'URL=https://example.org/') -Encoding ascii
Set-Content -LiteralPath $order -Value 'Sample.url' -Encoding utf8
$sampleHash = (Get-FileHash $sample).Hash
$orderHash = (Get-FileHash $order).Hash

# Repair while running and respect the user's disabled startup preference.
Remove-ItemProperty -LiteralPath $run -Name QuickDrawer
Run-Exe $setup '/S'
Wait-Until { App-Process $exe } 'Reinstalled app did not start'
Check (!(StartupCommand)) 'Repair re-enabled startup'
Check-Data
Set-ItemProperty -LiteralPath $run -Name QuickDrawer -Value $command
# Exercise the same confirmation button as a Start menu uninstall.
Add-Type @'
using System;
using System.Runtime.InteropServices;
public static class UninstallDialog {
    [DllImport("user32", CharSet=CharSet.Unicode)]
    public static extern IntPtr FindWindow(string className, string caption);
    [DllImport("user32")]
    public static extern IntPtr GetDlgItem(IntPtr dialog, int id);
    [DllImport("user32", CharSet=CharSet.Unicode)]
    public static extern bool PostMessage(IntPtr window, uint msg, IntPtr w, IntPtr l);
}
'@
Start-Process -FilePath (Join-Path $menu '卸载快捷抽屉.lnk')
Wait-Until { [UninstallDialog]::FindWindow('#32770', '卸载快捷抽屉') -ne [IntPtr]::Zero } 'Uninstall confirmation did not open'
$dialog = [UninstallDialog]::FindWindow('#32770', '卸载快捷抽屉')
$button = [UninstallDialog]::GetDlgItem($dialog, 1)
Check ($button -ne [IntPtr]::Zero) 'Missing uninstall button'
Check ([UninstallDialog]::PostMessage($button, 0xF5, [IntPtr]::Zero, [IntPtr]::Zero)) 'Could not confirm uninstall'
Check-Removed
Check-Data

# Upgrade from the original public single-file release in a different directory.
$old = Join-Path $env:RUNNER_TEMP 'QuickDrawer-1.7.exe'
Invoke-WebRequest 'https://github.com/fzlong/QuickDrawer/releases/download/v1.7.0/QuickDrawer.exe' -OutFile $old
Start-Process -FilePath $old -ArgumentList '--background' -WindowStyle Hidden
Wait-Until { (StartupCommand) -eq ('"' + $old + '" --background') } 'Original portable app did not start'
Run-Exe $setup
Wait-Until { !(App-Process $old) -and (App-Process $exe) } 'Portable process did not switch to installed copy'
Check ((StartupCommand) -eq $command) 'Upgrade did not migrate startup'
Check-Data
Run-Exe $uninstall '/S'
Check-Removed
Check-Data
Write-Output 'Passed clean installation, startup, Start menu, running upgrade, uninstall and data preservation.'
