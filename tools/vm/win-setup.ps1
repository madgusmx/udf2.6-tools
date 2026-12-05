# win-setup.ps1 - First-boot setup of a Windows test VM (run elevated).
#
# Shipped on a small helper ISO (label WINSETUP) by win-virtio-setup.sh.
# Installs the VirtIO drivers and the QEMU guest agent (used by Proxmox for
# clean shutdowns and for `qm guest exec`), the OpenSSH server (key login,
# PowerShell shell; key taken from authorized_keys on the same ISO), keeps
# the display and the VM awake during tests, and logs to C:\win-setup.log.

$ErrorActionPreference = 'Continue'
Start-Transcript -Path C:\win-setup.log -Append | Out-Null

$virtio = (Get-Volume | Where-Object { $_.FileSystemLabel -like 'virtio*' }).DriveLetter
if (-not $virtio) { Write-Output 'ERROR: virtio-win ISO not found'; Stop-Transcript; exit 1 }
Write-Output "virtio-win ISO on ${virtio}:"

# VirtIO drivers + QEMU guest agent (the guest-tools bundle contains both)
$p = Start-Process -Wait -PassThru "${virtio}:\virtio-win-guest-tools.exe" -ArgumentList '/install', '/quiet', '/norestart'
Write-Output "virtio-win-guest-tools exit code: $($p.ExitCode)"

# Fallback: install the guest agent MSI directly if the service is missing
if (-not (Get-Service -Name QEMU-GA -ErrorAction SilentlyContinue)) {
    $msi = "${virtio}:\guest-agent\qemu-ga-x86_64.msi"
    Start-Process -Wait msiexec.exe -ArgumentList '/i', $msi, '/qn', '/norestart'
}
Set-Service -Name QEMU-GA -StartupType Automatic -ErrorAction SilentlyContinue
Start-Service -Name QEMU-GA -ErrorAction SilentlyContinue
Write-Output "QEMU-GA: $((Get-Service -Name QEMU-GA -ErrorAction SilentlyContinue).Status)"

# OpenSSH server (key-only login as administrator, PowerShell as default shell).
# The Windows feature is used if present; otherwise it is installed (needs Windows Update).
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$cap = Get-WindowsCapability -Online -Name 'OpenSSH.Server*'
Write-Output "OpenSSH.Server capability: $($cap.State)"
if ($cap.State -ne 'Installed') { Add-WindowsCapability -Online -Name $cap.Name | Out-Null }
Set-Service -Name sshd -StartupType Automatic
Start-Service -Name sshd
New-ItemProperty -Path HKLM:\SOFTWARE\OpenSSH -Name DefaultShell -PropertyType String -Force `
    -Value C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe | Out-Null
if (Test-Path "$here\authorized_keys") {
    $ak = 'C:\ProgramData\ssh\administrators_authorized_keys'
    Copy-Item "$here\authorized_keys" $ak -Force
    icacls $ak /inheritance:r /grant 'Administrators:F' /grant 'SYSTEM:F' | Out-Null
}
if (-not (Get-NetFirewallRule -Name 'OpenSSH-Server-In-TCP' -ErrorAction SilentlyContinue)) {
    New-NetFirewallRule -Name 'OpenSSH-Server-In-TCP' -DisplayName 'OpenSSH Server' -Enabled True `
        -Direction Inbound -Protocol TCP -Action Allow -LocalPort 22 | Out-Null
}
Write-Output "sshd: $((Get-Service -Name sshd -ErrorAction SilentlyContinue).Status)"

# Never sleep or blank the screen on a test VM
powercfg /change monitor-timeout-ac 0
powercfg /change standby-timeout-ac 0
powercfg /change hibernate-timeout-ac 0

Write-Output 'win-setup: done'
Stop-Transcript | Out-Null
