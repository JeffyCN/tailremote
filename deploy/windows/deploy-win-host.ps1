# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
<#
.SYNOPSIS
  Standardized deployment script for TailRemote Windows Host on build machines
  (e.g. win-host-b, win-host-c), applying lessons learned from earlier Windows hosts:
    1. Registers an Interactive scheduled task with RunLevel=Highest (prevents UIPI
       from blocking mouse/keyboard input on elevated terminals).
    2. Enables Direct/LAN mode on port 7444.
    3. Restricts port 7444/7443 to EasyTier (10.144.144.0/24) via Windows Firewall,
       with an automatic 150-second deadman rollback unless confirmed.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File deploy-win-host.ps1 `
    -BinDir "C:\Users\jeffy\AppData\Local\TailRemote\Bin\TailRemote" `
    -DesktopUser "jeffy" `
    -EasyTierCidr "10.144.144.0/24"
#>
param(
  [string]$BinDir = "C:\Users\jeffy\AppData\Local\TailRemote\Bin\TailRemote",
  [string]$DesktopUser = "jeffy",
  [string]$EasyTierCidr = "10.144.144.0/24",
  [string]$TailscaleCidr = "100.64.0.0/10",
  [int]$Port = 7444,
  [switch]$ApplyFirewall,
  [switch]$ConfirmFirewall
)

$ErrorActionPreference = "Stop"
$ExePath = Join-Path $BinDir "TailRemote.exe"
$TaskName = "TailRemoteHost"
$DeadmanTask = "TailRemoteFwDeadman"
$ConfirmFlag = "C:\Windows\Temp\tailremote-fw-confirmed.flag"

if ($ConfirmFirewall) {
  Set-Content -Path $ConfirmFlag -Value "ok" -Encoding ASCII
  Unregister-ScheduledTask -TaskName $DeadmanTask -Confirm:$false -ErrorAction SilentlyContinue
  Write-Host "Firewall change confirmed; deadman rollback cancelled."
  exit 0
}

if (-not (Test-Path $ExePath)) {
  throw "TailRemote.exe not found at $ExePath. Extract official portable zip first."
}

# 1. Register Interactive + Highest scheduled task so UIPI does not drop input on elevated terminals
$action = New-ScheduledTaskAction -Execute $ExePath -WorkingDirectory $BinDir
$trigger = New-ScheduledTaskTrigger -AtLogOn -User $DesktopUser
$principal = New-ScheduledTaskPrincipal -UserId $DesktopUser -LogonType Interactive -RunLevel Highest
$settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit (New-TimeSpan -Days 0) -RestartCount 3 -RestartInterval (New-TimeSpan -Minutes 1)

Unregister-ScheduledTask -TaskName $TaskName -Confirm:$false -ErrorAction SilentlyContinue
Register-ScheduledTask -TaskName $TaskName -Action $action -Trigger $trigger -Principal $principal -Settings $settings | Out-Null
Start-ScheduledTask -TaskName $TaskName
Start-Sleep -Seconds 3

# 2. Enable Direct/LAN mode via CLI
$CliPath = Join-Path $BinDir "tailremote.exe"
if (Test-Path $CliPath) {
  & $CliPath direct on --port $Port | Write-Host
  Write-Host "--- Current Direct Status (save token into gateway.json) ---"
  & $CliPath status --json | Write-Host
}

# 3. Optional firewall narrowing with 150s deadman rollback
if ($ApplyFirewall) {
  Remove-Item $ConfirmFlag -Force -ErrorAction SilentlyContinue

  # Schedule 150s deadman rollback as SYSTEM before modifying firewall rules
  $rollbackCmd = "if not exist $ConfirmFlag (netsh advfirewall firewall delete rule name=""TailRemote-Block-Tailscale-7444"" & netsh advfirewall firewall delete rule name=""TailRemote-Block-Tailscale-7443"" & netsh advfirewall firewall delete rule name=""TailRemote-Allow-EasyTier-7444"")"
  $dmAction = New-ScheduledTaskAction -Execute "cmd.exe" -Argument "/c $rollbackCmd"
  $dmTrigger = New-ScheduledTaskTrigger -Once -At ((Get-Date).AddSeconds(150))
  $dmPrincipal = New-ScheduledTaskPrincipal -UserId "SYSTEM" -LogonType ServiceAccount -RunLevel Highest
  # If the machine reboots inside the 150 s window, the trigger time passes
  # while the box is down; without StartWhenAvailable Task Scheduler would
  # drop the missed run and the firewall rollback would never fire, leaving
  # the rules in place. StartWhenAvailable lets it run at the next chance.
  $dmSettings = New-ScheduledTaskSettingsSet -StartWhenAvailable
  Unregister-ScheduledTask -TaskName $DeadmanTask -Confirm:$false -ErrorAction SilentlyContinue
  Register-ScheduledTask -TaskName $DeadmanTask -Action $dmAction -Trigger $dmTrigger -Principal $dmPrincipal -Settings $dmSettings | Out-Null

  # Remove stale rules
  Get-NetFirewallRule -DisplayName "TailRemote-*" -ErrorAction SilentlyContinue | Remove-NetFirewallRule -ErrorAction SilentlyContinue

  # Allow EasyTier subnet to 7444 (and block Tailscale CGNAT range explicitly on Private profile)
  New-NetFirewallRule -DisplayName "TailRemote-Allow-EasyTier-7444" -Direction Inbound -Action Allow -Protocol TCP -LocalPort $Port -RemoteAddress $EasyTierCidr -Profile Private,Domain,Public | Out-Null
  New-NetFirewallRule -DisplayName "TailRemote-Block-Tailscale-7444" -Direction Inbound -Action Block -Protocol TCP -LocalPort $Port -RemoteAddress $TailscaleCidr -Profile Any | Out-Null
  New-NetFirewallRule -DisplayName "TailRemote-Block-Tailscale-7443" -Direction Inbound -Action Block -Protocol TCP -LocalPort ($Port - 1) -RemoteAddress $TailscaleCidr -Profile Any | Out-Null

  Write-Host "Firewall rules applied with 150s deadman rollback."
  Write-Host "Verify SSH + EasyTier access now, then run: .\deploy-win-host.ps1 -ConfirmFirewall"
}
