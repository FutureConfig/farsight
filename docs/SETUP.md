# Connecting Farsight to another PC

Windows does not let one PC look inside another out of the box, so each machine
you want to watch needs **one command run once, as administrator**. After that
Farsight connects on its own every time; nothing stays installed and nothing
runs on that machine while Farsight is closed.

There are two ways in. Farsight tries SSH first and falls back to WinRM.

| | SSH (recommended) | WinRM |
| --- | --- | --- |
| On the watched PC | one command | one command |
| On the Farsight PC | nothing (a key is created for you) | approve one administrator prompt per machine |
| Sign-in | key, never a password | Windows account; saved encrypted if it differs from yours |
| Sample rate changes, End process | instant | reconnects / separate call |
| Already on by default | Windows Server 2025 (installed, off) | Windows Server (on); domain-joined PCs often |

## SSH

**1. On the Farsight PC**, click **+ Add machine** and then **Copy SSH setup
command**. If this PC has no SSH key yet, Farsight offers to create one.

**2. On the PC you want to watch**, open PowerShell as administrator (Win+X, then
*Terminal (Admin)*), paste, press Enter. It prints the name to use, for example
`sam@OFFICE-PC`.

**3. Back in Farsight**, type that name into the same panel and press Enter.

For a machine reached over a VPN or the internet, use the address you would
give `ssh`, with `:port` if it is not 22 (`sam@build.example.net:2222`).

What the command does, in order:

1. Installs Microsoft's *OpenSSH Server* Windows feature if it is not there.
2. Sets the `sshd` service to start automatically and starts it.
3. Adds the Farsight PC's public key to
   `C:\ProgramData\ssh\administrators_authorized_keys` and locks that file down
   to Administrators and SYSTEM (OpenSSH ignores it otherwise).
4. Makes sure the firewall allows SSH on Private and Domain networks.

Variations are in [`setup/Enable-FarsightTarget.ps1`](../setup/Enable-FarsightTarget.ps1),
which does the same job with options:

```powershell
# the same as the copied command
.\Enable-FarsightTarget.ps1 -PublicKey 'ssh-ed25519 AAAA... you@VIEWER'

# connect as a non-administrator account instead (graphs work; End process is limited to that user's own,
# and the Files view, Net column, Clear standby and drive health are unavailable: Windows keeps those for administrators)
.\Enable-FarsightTarget.ps1 -PublicKey '...' -StandardUser sam

# the network is marked "Public" and you do not want to change that
.\Enable-FarsightTarget.ps1 -PublicKey '...' -AllowPublicNetwork

# take the key back out
.\Enable-FarsightTarget.ps1 -Undo -PublicKey '...'
```

To check from the Farsight PC without Farsight: `ssh sam@OFFICE-PC hostname`
should print the machine name without asking for a password.

## WinRM

Use this where you cannot or do not want to turn on SSH.

**1. On the PC you want to watch** (PowerShell as administrator), either paste
what **Copy WinRM setup command** in the **+ Add machine** panel gives you, or
run `.\Enable-FarsightTarget.ps1 -WinRM`. It:

* turns on PowerShell remoting (`Enable-PSRemoting`), and
* sets `LocalAccountTokenFilterPolicy`, without which a *local* administrator
  account connecting from the network is refused. That setting applies to every
  remote-admin protocol on that PC, so only use it on a network you trust.
  Domain accounts do not need it.

**2. In Farsight**, add the machine with **WinRM** selected, then click **…** on
its card (or right-click it):

* **Trust for WinRM (administrator)…** – on PCs that are not in a domain, Windows
  will not send a sign-in to a machine unless it is in this PC's *TrustedHosts*
  list. This adds the one name; Windows asks you to approve it.
* **Sign in for WinRM…** – only if the account on that machine is not the same
  name and password as the one you are logged in with here. Use `OFFICE-PC\sam`
  for a local account or the e-mail address for a Microsoft account. The
  password is encrypted for your Windows account with DPAPI and kept in
  `%APPDATA%\Farsight\signin-<machine>.txt`; **Forget WinRM sign-in** deletes it.

In an Active Directory domain neither step is needed: Kerberos does both jobs.

## Choosing the connection

A machine written as `office-pc` or `sam@office-pc` uses SSH, then WinRM.
`ssh:office-pc` and `winrm:office-pc` pin one. The same choice is under
**Connect using** in the card's right-click menu, and it is saved in
`%APPDATA%\Farsight\hosts.txt`. Once a machine is connected, the tag on its
card says which of the two it ended up using: **SSH** or **WinRM**.

## When it does not connect

The card and the header show the reason. The common ones:

| Message | Meaning | Fix |
| --- | --- | --- |
| `ssh: connect to host … port 22: Connection refused` / `timed out` | no SSH server, or the firewall is closed | run the SSH setup command there; if that network is "Public", see `-AllowPublicNetwork` |
| `Permission denied (publickey…)` | SSH is on but this PC's key is not authorised for that account | run the setup command again; check you are connecting as an administrator account, or use `-StandardUser` |
| `Could not resolve hostname` | the name is not known on this network | use the IP address |
| `WinRM: this PC does not trust … yet` | TrustedHosts | right-click, **Trust for WinRM** |
| `WinRM: access denied` | wrong account, or a local admin without `LocalAccountTokenFilterPolicy` | **Sign in for WinRM**; re-run the WinRM setup command there |
| `WinRM: … cannot connect to the destination` | remoting is off there, or the firewall is closed | run the WinRM setup command there |
| `Could not copy the agent` | the helper could not be written to that account's `%TEMP%` | check disk space and antivirus quarantine on that machine |

For the full exchange, start Farsight with `FARSIGHT_LOG=<file>` set: every
ssh, scp and WinRM attempt is recorded with how it ended.

## What ends up where

| Where | What | Removed by |
| --- | --- | --- |
| watched PC, `%TEMP%\farsight-agent-<hash>.exe` | the ~660 KB sampler; runs only during a session | delete it; older copies are cleaned up automatically |
| watched PC, event trace session `Farsight-IO-<pid>` | in memory only, while the sampler runs as an administrator; feeds the Files view and Net column | stops with the sampler; if the sampler was killed, the next session or a reboot clears it, or `logman stop Farsight-IO-<pid> -ets` (elevated; `logman query -ets` lists the name) |
| watched PC with an AMD RAID device in use and RAIDXpert2 installed | nothing is left behind: the sampler, as an administrator, runs RAIDXpert2's own `rcadm.exe -M -qa` every two minutes to read array and disk state. It is not run on any other machine | nothing to remove |
| watched PC, `administrators_authorized_keys` | one line: the Farsight PC's public key | `Enable-FarsightTarget.ps1 -Undo -PublicKey …` |
| Farsight PC, `%USERPROFILE%\.ssh\id_ed25519` | your SSH key (only created if you had none) | delete the two `id_ed25519*` files |
| Farsight PC, `%APPDATA%\Farsight\` | machine list, view settings, saved WinRM sign-ins, usage-statistics choices and counts, and the log of what was sent | delete the folder |
| Farsight PC, WinRM TrustedHosts | names you approved | `Set-Item WSMan:\localhost\Client\TrustedHosts ''` (elevated) |
