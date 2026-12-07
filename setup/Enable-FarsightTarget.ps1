<#
.SYNOPSIS
    Prepares this PC to be watched by Farsight running on another PC.

.DESCRIPTION
    Run this ON THE MACHINE YOU WANT TO WATCH, in PowerShell as administrator.
    It only switches on things that ship with Windows; nothing is downloaded
    except, if it is missing, Microsoft's own OpenSSH Server feature.

    SSH (recommended) - pass the public key of the PC that runs Farsight:
        .\Enable-FarsightTarget.ps1 -PublicKey 'ssh-ed25519 AAAA... you@VIEWER'
      Farsight shows that key under "Copy SSH setup command for another PC".

    WinRM - for machines where SSH is not wanted:
        .\Enable-FarsightTarget.ps1 -WinRM

    Undo everything this script can have done:
        .\Enable-FarsightTarget.ps1 -Undo [-PublicKey '...']

.PARAMETER PublicKey
    One line from the viewer PC's %USERPROFILE%\.ssh\id_ed25519.pub.

.PARAMETER StandardUser
    Authorise the key for this non-administrator account instead of for
    administrators. Farsight then connects as that user: it sees every graph,
    but cannot end processes that belong to other accounts.

.PARAMETER AllowPublicNetwork
    Also allow SSH from the local subnet while the network is marked "Public".
    Windows only opens the port on Private and Domain networks by default.
#>
[CmdletBinding(DefaultParameterSetName = 'Ssh')]
param(
    [Parameter(ParameterSetName = 'Ssh')]
    [Parameter(ParameterSetName = 'Undo')]
    [string]$PublicKey,

    [Parameter(ParameterSetName = 'Ssh')]
    [string]$StandardUser,

    [Parameter(ParameterSetName = 'Ssh')]
    [switch]$AllowPublicNetwork,

    [Parameter(ParameterSetName = 'WinRM', Mandatory)]
    [switch]$WinRM,

    [Parameter(ParameterSetName = 'Undo', Mandatory)]
    [switch]$Undo
)

$ErrorActionPreference = 'Stop'

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    throw 'Run this in PowerShell as administrator (Win+X, then Terminal (Admin)).'
}

$adminKeys = Join-Path $env:ProgramData 'ssh\administrators_authorized_keys'
$publicRule = 'Farsight-SSH-LocalSubnet'
$tokenPolicyKey = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System'

function Remove-KeyLine([string]$Path, [string]$Key) {
    if (-not $Key -or -not (Test-Path -LiteralPath $Path)) { return }
    $kept = @(Get-Content -LiteralPath $Path | Where-Object { $_.Trim() -ne $Key.Trim() })
    Set-Content -LiteralPath $Path -Value $kept -Encoding ascii
    Write-Host "Removed the key from $Path"
}

# ---------------------------------------------------------------- undo ----
if ($Undo) {
    Remove-KeyLine $adminKeys $PublicKey
    Get-NetFirewallRule -Name $publicRule -ErrorAction SilentlyContinue | Remove-NetFirewallRule
    Write-Host ''
    Write-Host 'Left in place, because other tools may rely on them:'
    Write-Host '  - the OpenSSH Server feature and the sshd service  (Stop-Service sshd; Set-Service sshd -StartupType Disabled)'
    Write-Host '  - PowerShell remoting                              (Disable-PSRemoting -Force)'
    Write-Host "  - LocalAccountTokenFilterPolicy                    (Remove-ItemProperty '$tokenPolicyKey' LocalAccountTokenFilterPolicy)"
    return
}

# --------------------------------------------------------------- WinRM ----
if ($WinRM) {
    # -SkipNetworkProfileCheck: on a "Public" network Windows otherwise refuses;
    # with it, the firewall rule it creates for Public is limited to the local subnet.
    Enable-PSRemoting -SkipNetworkProfileCheck -Force | Out-Null

    # Without this, a local administrator account connecting from the network
    # gets a filtered, non-administrator token and WinRM answers "Access is denied".
    # It applies to every remote-admin protocol on this PC, so only use it on a
    # network you trust. Domain accounts do not need it.
    Set-ItemProperty -Path $tokenPolicyKey -Name LocalAccountTokenFilterPolicy -Value 1 -Type DWord

    Write-Host ''
    Write-Host "Done. In Farsight, add this machine as:  winrm:$env:COMPUTERNAME"
    Write-Host 'Then on the Farsight PC: right-click the machine, "Trust for WinRM", and "Sign in for WinRM"'
    Write-Host 'unless the same account name and password exist on both PCs.'
    return
}

# ----------------------------------------------------------------- SSH ----
if (-not $PublicKey) {
    throw 'Pass -PublicKey with the key from the Farsight PC (or use -WinRM). See Get-Help .\Enable-FarsightTarget.ps1'
}
$PublicKey = $PublicKey.Trim()
if ($PublicKey -notmatch '^(ssh-(ed25519|rsa)|ecdsa-sha2-\S+|sk-\S+) [A-Za-z0-9+/=]+( .*)?$') {
    throw 'That does not look like an SSH public key. It should start with "ssh-ed25519 AAAA...".'
}

if (-not (Get-Service sshd -ErrorAction SilentlyContinue)) {
    Write-Host 'Installing the Windows OpenSSH Server feature (this can take a minute)...'
    Add-WindowsCapability -Online -Name 'OpenSSH.Server~~~~0.0.1.0' | Out-Null
}
Set-Service sshd -StartupType Automatic
Start-Service sshd

if (-not (Get-NetFirewallRule -Name 'OpenSSH-Server-In-TCP' -ErrorAction SilentlyContinue)) {
    New-NetFirewallRule -Name 'OpenSSH-Server-In-TCP' -DisplayName 'OpenSSH Server (sshd)' -Direction Inbound `
        -Protocol TCP -LocalPort 22 -Action Allow -Profile Private, Domain | Out-Null
}
if ($AllowPublicNetwork -and -not (Get-NetFirewallRule -Name $publicRule -ErrorAction SilentlyContinue)) {
    New-NetFirewallRule -Name $publicRule -DisplayName 'OpenSSH Server for Farsight (local subnet only)' `
        -Direction Inbound -Protocol TCP -LocalPort 22 -Action Allow -Profile Public -RemoteAddress LocalSubnet | Out-Null
}

if ($StandardUser) {
    $profilePath = (Get-CimInstance Win32_UserProfile | Where-Object {
            $_.LocalPath -and (Split-Path $_.LocalPath -Leaf) -ieq $StandardUser } | Select-Object -First 1).LocalPath
    if (-not $profilePath) { throw "No profile found for user '$StandardUser'. That account has to have signed in once." }
    $dir = Join-Path $profilePath '.ssh'
    $file = Join-Path $dir 'authorized_keys'
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    $who = $StandardUser
} else {
    # OpenSSH for Windows reads this one file for every member of Administrators,
    # and ignores it unless only Administrators and SYSTEM can write to it.
    $file = $adminKeys
    $who = $env:USERNAME
}

$present = (Test-Path -LiteralPath $file) -and (Select-String -LiteralPath $file -SimpleMatch $PublicKey -Quiet)
if (-not $present) { Add-Content -LiteralPath $file -Value $PublicKey -Encoding ascii }
if (-not $StandardUser) {
    & icacls $file /inheritance:r /grant '*S-1-5-32-544:F' '*S-1-5-18:F' | Out-Null
}

$category = (Get-NetConnectionProfile | Select-Object -First 1).NetworkCategory
Write-Host ''
Write-Host "Done. In Farsight, add this machine as:  $who@$env:COMPUTERNAME"
if ($category -eq 'Public' -and -not $AllowPublicNetwork) {
    Write-Host ''
    Write-Host 'Note: this network is marked "Public", where Windows keeps the SSH port closed.' -ForegroundColor Yellow
    Write-Host 'Either mark the network Private (Settings > Network & internet), or run this again with -AllowPublicNetwork.' -ForegroundColor Yellow
}
