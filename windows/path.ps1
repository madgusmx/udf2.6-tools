# path.ps1 add|remove DIR - DIR in the machine's PATH, for the installer. Done
# here and not in NSIS: its strings are short and would cut a long PATH. What is
# there is kept as it is written (%SystemRoot% stays %SystemRoot%).
param([string]$What, [string]$Dir)
$ErrorActionPreference = "Stop"
$name = "SYSTEM\CurrentControlSet\Control\Session Manager\Environment"
$k = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($name, $true)
$old = $k.GetValue("Path", "", [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
$parts = @($old -split ";")
$there = @($parts | Where-Object { $_.TrimEnd("\") -eq $Dir.TrimEnd("\") }).Count -gt 0
if ($What -eq "add" -and -not $there) {
    $new = $old.TrimEnd(";") + ";" + $Dir
} elseif ($What -eq "remove" -and $there) {
    $new = @($parts | Where-Object { $_.TrimEnd("\") -ne $Dir.TrimEnd("\") }) -join ";"
} else {
    exit 0
}
if (-not $old) { throw "the machine's PATH could not be read: left alone" }
$k.SetValue("Path", $new, $k.GetValueKind("Path"))
$k.Close()
