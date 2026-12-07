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
    if (!$process.WaitForExit(30000)) {
        Get-Process | Where-Object MainWindowHandle -ne 0 | Format-Table Id, ProcessName, MainWindowTitle
        throw "Process timed out: $path $options"
    }
    Check ($process.ExitCode -eq 0) "Process failed: $path ($($process.ExitCode))"
}
function App-Process($path) {
    Get-Process -Name ([IO.Path]::GetFileNameWithoutExtension($path)) -ErrorAction SilentlyContinue |
        Where-Object { $_.Path -eq $path }
}
function Check-Removed {
    try {
        Wait-Until { !(Test-Path $arp) -and !(Test-Path $install) -and !(Test-Path $menu) } 'Incomplete uninstall'
    } catch {
        Write-Output "Registration present: $(Test-Path $arp). Start menu present: $(Test-Path $menu). Startup: $(StartupCommand)"
        Get-ChildItem -LiteralPath $install -Force -ErrorAction SilentlyContinue | Select-Object Name, Length
        Get-CimInstance Win32_Process -Filter "Name = '快捷抽屉.exe' OR Name = 'Un.exe'" | Select-Object ProcessId, Name, CommandLine
        throw
    }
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
Run-Exe $exe '--prepare-uninstall'
Start-Process -FilePath (Join-Path $menu '快捷抽屉.lnk')
Wait-Until { App-Process $exe } 'The Start menu shortcut did not launch the installed application'
Write-Output 'Verified a clean, empty drawer and the Start menu launch shortcut.'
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
    [DllImport("user32", CharSet=CharSet.Unicode)]
    public static extern bool PostMessage(IntPtr window, uint msg, IntPtr w, IntPtr l);
}
'@
Start-Process -FilePath (Join-Path $menu '卸载快捷抽屉.lnk')
function Uninstall-Window {
    # NSIS runs a temporary copy and appends the page title to the window caption.
    Get-Process |
        Where-Object { $_.MainWindowTitle -like '卸载快捷抽屉*' } |
        Select-Object -First 1
}
try {
    Wait-Until { Uninstall-Window } 'Uninstall confirmation did not open'
} catch {
    Get-Process | Where-Object MainWindowHandle -ne 0 | Format-Table Id, ProcessName, MainWindowTitle
    throw
}
$dialog = Uninstall-Window
Write-Output "Opened uninstall window '$($dialog.MainWindowTitle)'."
Check ([UninstallDialog]::PostMessage($dialog.MainWindowHandle, 0x111, [IntPtr]1, [IntPtr]::Zero)) 'Could not confirm uninstall'
Check-Removed
Check ($dialog.WaitForExit(10000)) 'Uninstall finished removing files but did not exit'
Check-Data
Write-Output 'Verified the interactive uninstall removed the program and kept the test shortcut.'

# Upgrade from the original public single-file release in a different directory.
$old = Join-Path $env:RUNNER_TEMP 'QuickDrawer-1.7.exe'
Invoke-WebRequest 'https://github.com/fzlong/QuickDrawer/releases/download/v1.7.0/QuickDrawer.exe' -OutFile $old
Start-Process -FilePath $old -ArgumentList '--background' -WindowStyle Hidden
Wait-Until { (StartupCommand) -eq ('"' + $old + '" --background') } 'Original portable app did not start'
Write-Output 'Started the public v1.7.0 binary with its original login command.'
Run-Exe $setup
Wait-Until { !(App-Process $old) -and (App-Process $exe) } 'Portable process did not switch to installed copy'
Wait-Until { [UninstallDialog]::FindWindow('QuickDrawer.Drawer.9DCA7831', '快捷抽屉') -ne [IntPtr]::Zero } 'Upgrade did not open a drawer'
Check ((StartupCommand) -eq $command) 'Upgrade did not migrate startup'
Check-Data
Run-Exe $uninstall '/S'
Check-Removed
Check-Data
Write-Output 'Passed clean installation, startup, Start menu, running upgrade, uninstall and data preservation.'
