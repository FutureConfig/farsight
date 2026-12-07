<p align="center">
  <img src="docs/icon.png" width="96" alt="">
</p>

<h1 align="center">Farsight</h1>

<p align="center">
  <b>Task Manager for your <i>other</i> PCs.</b><br>
  Live CPU, memory, GPU and process graphs for every Windows machine you own,<br>
  sampled up to 20 times a second, drawn at your display's refresh rate, in HDR,<br>
  with nothing installed on the machines you watch.
</p>

<p align="center">
  <img src="https://img.shields.io/badge/Windows-10%20%7C%2011%20%7C%20Server-0078D4?logo=windows11&logoColor=white" alt="Windows 10, 11 and Server">
  <img src="https://img.shields.io/badge/C%2B%2B20-Win32%20%2B%20Direct2D-00599C?logo=cplusplus&logoColor=white" alt="C++20, Win32 and Direct2D">
  <img src="https://img.shields.io/badge/single%20exe-under%201%20MB-1FD5FF" alt="Single exe under 1 MB">
  <img src="https://img.shields.io/badge/licence-MIT-6DFF45" alt="MIT licence">
</p>

<p align="center">
  <img src="docs/screenshot.png" alt="Farsight watching four machines. The selected one, a streaming PC, shows CPU, a per-core heat map, memory, two GPUs with separate lines for 3D, decode, encode and copy work, disk, network and a process list.">
</p>

<p align="center"><sub>Rendered by the app itself in <code>--demo</code> mode: invented machines, synthetic load.</sub></p>

## Why it exists

Windows has a superb local Task Manager and nothing like it for the PC in the
next room. The existing answers are a browser dashboard that shows one machine
at a time, command-line tools that refresh once a second, or a monitoring stack
that wants a service installed on every box. Farsight is the tool that was
missing: open it, and every machine is just *there*, moving.

- **Fast enough to feel live.** 10 samples a second by default, 20 if you want
  them. Per-core CPU comes from cycle counters, so it is exact at that rate
  rather than quantised to the scheduler tick.
- **Nothing installed on the machines you watch.** No service, no open port, no
  tray icon. A 260 KB helper is copied to `%TEMP%` over SSH on first connect,
  runs only while you are watching, and exits the moment you stop.
- **The GPU, properly.** Load, VRAM and temperature for every adapter, with a
  separate line for each kind of work: 3D, compute, video decode, video encode,
  copy. You can see at a glance that the encoder is busy but 3D is idle.
- **Built for HDR.** A native scRGB swap chain, not a web view. Graph lines climb
  into your display's headroom as load rises, and accent colours reach beyond
  sRGB. On an SDR display it simply looks sharp.
- **Smooth, and cheap.** Graphs scroll at your monitor's refresh rate from cached
  GPU geometry, for a fraction of a millisecond of CPU per frame.
- **Small.** One executable under 1 MB. No installer, no runtime, no telemetry.

## See it in ten seconds

No second PC handy? Demo mode fills the app with four invented machines:

```powershell
.\farsight.exe --demo
```

<table>
  <tr>
    <td width="50%"><img src="docs/screenshot-forge.png" alt="A 64-thread workstation with two GPUs under compute load"></td>
    <td width="50%"><img src="docs/screenshot-add-machine.png" alt="The Add a machine panel, with a name field, a choice of SSH or WinRM, and buttons that copy a setup command"></td>
  </tr>
  <tr>
    <td align="center"><sub>64 threads as a heat map, two GPUs side by side</sub></td>
    <td align="center"><sub>Adding a machine, with the setup command one click away</sub></td>
  </tr>
</table>

## How it compares

|  | Farsight | Task Manager | Windows Admin Center | `typeperf` / PsList | Sensor apps with remote mode |
| --- | :---: | :---: | :---: | :---: | :---: |
| Watches other PCs | yes | no | yes | yes | yes |
| Several machines on screen at once | yes | – | one at a time | counters only | yes |
| Refresh | 0.05 – 0.5 s | – | not documented | 1 s | seconds |
| GPU load split by kind of work | yes | local only | not documented | no | no |
| GPU temperature and VRAM | yes | local only | not documented | no | yes |
| Process list with End process | yes | local only | yes | yes | no |
| Needs software left running on each PC | no | – | no | no | yes |
| Native, GPU-drawn UI | yes | yes | browser | console | varies |

Based on each tool's own documentation at the time of writing. Corrections welcome.

## Get started

**1. Get it.** Download `farsight.exe` from the
[latest release](https://github.com/mrjamesroe/farsight/releases/latest). That
one file is the whole program; put it anywhere.

The exe is not code-signed yet, so Windows SmartScreen will warn the first time
you run it (*More info*, then *Run anyway*). If you would rather not trust a
download, build it yourself: with the MSVC C++ build tools (Visual Studio 2022
or the standalone Build Tools) and a Windows 10/11 SDK installed,

```powershell
git clone https://github.com/mrjamesroe/farsight.git
cd farsight
.\build.cmd
```

produces `build\farsight.exe`.

**2. Run it.** This PC is listed straight away.

**3. Add another machine.** Click **+ Add machine**, then **Copy SSH setup
command**. Paste that into PowerShell (as administrator) on the other PC, once.
It switches on Windows' own OpenSSH server and authorises your key; it prints
the name to type back into Farsight. That is the entire setup.

Full details, the WinRM alternative, what each command changes and how to undo
it are in **[docs/SETUP.md](docs/SETUP.md)**.

## Using it

| To | Do this |
| --- | --- |
| Switch machine | click its card, or Up / Down / Tab |
| Add a machine | **+ Add machine**: a name, IP address or `user@name` (add `:port` if it is not the usual one), then Enter |
| Remove a machine | hover its card and click **×**, or select it and press Delete; the app asks first |
| Reconnect, choose SSH or WinRM, WinRM trust and sign-in | hover the card and click **…**, or right-click it |
| Change the time window or sample rate | controls at the top right (30 s to 5 min, 2 to 20 Hz) |
| Tune HDR intensity | click the HDR chip: off / subtle / vivid / max |
| Inspect a moment | hover any graph |
| Sort processes | click a column header; wheel to scroll |
| End a process | right-click its row; the app asks first |
| See frame time | F3 |

Window position, time window, sample rate, HDR level and sort order are
remembered in `%APPDATA%\Farsight\settings.ini`; the machine list is in
`hosts.txt` beside it.

### Machines that are not on your network

Farsight only needs to open an SSH (or WinRM) connection, so anything this PC
can reach works: another site over a VPN such as Tailscale or WireGuard, or a
machine on the internet. Use the address you would give `ssh`, with `:port` if
needed (`sam@build.example.net:2222`). An alias from `%USERPROFILE%\.ssh\config`
works too, which is how to use a jump host or a particular key.

Exposing SSH to the internet is a decision to make deliberately; a VPN is the
safer route. WinRM over plain HTTP belongs on networks you trust.

## How it works

```mermaid
flowchart LR
    subgraph you["Your PC"]
        V["farsight.exe<br/>Win32 · Direct2D · HDR"]
    end
    subgraph them["Each watched PC"]
        S["OpenSSH server or WinRM<br/>(both ship with Windows)"]
        A["farsight-agent.exe<br/>260 KB, in %TEMP%,<br/>alive only for the session"]
        S --> A
    end
    V -- "ssh / PowerShell remoting" --> S
    A -- "10 – 20 samples a second" --> V
```

**SSH is tried first.** The viewer runs the agent through `ssh` and reads a
binary stream from its stdout. If the agent is not there yet (first connect, or
a new build) it is copied over with `scp` first; it is embedded in
`farsight.exe`. When the SSH session ends, so does the agent.

**WinRM is the fallback.** If SSH cannot connect, a hidden `powershell.exe` opens
a PowerShell remoting session, copies the agent if needed and runs it. A remoting
pipeline carries text, not bytes, so the agent writes one base64 line per frame.
On PCs outside a domain the viewer has to trust the machine (one administrator
approval) and may need a saved sign-in, which is kept encrypted with DPAPI. In a
domain, Kerberos makes both unnecessary.

A machine can be pinned to one transport from its card menu, or by writing it
as `ssh:name` or `winrm:name`.

### What is measured

| Metric | Source | Notes |
| --- | --- | --- |
| CPU per logical processor | idle cycle counters (`QueryIdleProcessorCycleTimeEx`) against the TSC | exact at any sample rate; the kernel's tick-based times are too coarse below about 250 ms and are only used for the kernel share and as a fallback |
| Memory | `GetPerformanceInfo` | in use, commit, cache |
| GPU load, VRAM, temperature | `D3DKMTQueryStatistics`, `D3DKMTQueryAdapterInfo` | the same kernel statistics Task Manager reads. Each kind of work is the busiest engine of that kind; the headline figure is the busiest engine overall. Engine queries call into the display driver (0.1 to 0.8 ms each), so busy engines are read every sample and idle ones about once a second |
| Disk | `IOCTL_DISK_PERFORMANCE` per physical drive | read and write rate, active time |
| Network | `GetIfEntry2` over physical adapters | |
| Processes | `NtQuerySystemInformation`, once a second | CPU, private working set, GPU, I/O |

A full sample costs the watched machine about 2 ms, so even 20 Hz is a few
percent of one core. Beyond that the GPU driver queries are the limit, not
anything in this program.

### Rendering

- A flip-model swap chain in `R16G16B16A16_FLOAT` (scRGB), drawn with Direct2D.
- Neutral UI sits at the system's SDR white level; accents use the headroom
  above it and are pushed toward Rec.2020 primaries. On SDR the same code stays
  in range.
- Two layers. Panels, text and the process table are cached and repainted only
  when data or input changes. Graphs, the heat map and meters are drawn every
  vsync from cached GPU geometry that is merely translated, so scrolling is
  smooth for well under a millisecond of CPU per frame.
- Input is handled on the window thread and rendering on its own thread, so
  moving or resizing the window never stalls the graphs.

## What it does to your machines

A tool that copies a program to other computers should be plain about it.

- **On a watched PC:** one file, `%TEMP%\farsight-agent-<hash>.exe`. It runs only
  during a session, reads performance counters, and can end a process when you
  ask it to. It opens no ports and survives no reboot. Older copies are removed
  when a newer build is deployed.
- **To get in:** the setup command adds one line (your public key) to that PC's
  `administrators_authorized_keys`, or turns on PowerShell remoting. Both are
  reversible; `setup/Enable-FarsightTarget.ps1 -Undo` does it.
- **On your PC:** a machine list, view settings and any WinRM sign-ins you chose
  to save, all under `%APPDATA%\Farsight`. An SSH key is created only if you had
  none, and only after asking.
- **Nowhere else.** There is no account, no cloud, no telemetry and no update
  check. The source is all here.

Security software may still object: pushing and running an executable remotely
is the same shape as tools it is right to be wary of. If a helper is quarantined,
the machine's card says the agent could not be copied or started.

## Status

Farsight is young. What has been exercised on real hardware:

- SSH end to end: deploy, 10 and 20 Hz, End process, clean exit, explicit ports.
- Automatic fallback from SSH to WinRM, and WinRM error reporting.
- Adding and removing machines in the app, both copy-setup buttons, the GPU
  work breakdown.

What has not, yet:

- **A complete WinRM session against a real machine.** The viewer side of that
  path is tested against a local stand-in; the remoting script, the TrustedHosts
  prompt, the sign-in dialog and `Enable-FarsightTarget.ps1` are syntax-checked
  but have not been run. Treat WinRM as experimental and please report how it
  goes.
- Non-NVIDIA discrete GPUs, more than two GPUs, ARM64 targets.

Known gaps: totals only for disk and network (the busiest disk is named), and
the machine list does not scroll if it outgrows the window.

## Building and layout

`build.cmd` builds everything; `build.cmd dev` writes `build\farsight-dev.exe`
instead, so a copy of Farsight that is already running does not block the build.

| File | Purpose |
| --- | --- |
| `src/proto.h` | wire format shared by agent and viewer |
| `src/collector.cpp` | all sampling code (used in-process for this PC, and by the agent) |
| `src/agent.cpp` | the remote agent: sample, write frames to stdout |
| `src/model.h` | per-machine history and the SSH and WinRM connection threads |
| `src/app.cpp` | window, HDR renderer, UI |
| `src/demo.h` | the invented machines behind `--demo` |
| `setup/Enable-FarsightTarget.ps1` | prepares a PC to be watched (SSH or WinRM), with undo |

Handy when something misbehaves:

- `farsight-agent.exe --dump` prints one machine's readings as text.
- `FARSIGHT_LOG=<file>` records every ssh, scp and WinRM attempt and how it ended.
- `FARSIGHT_DATA=<folder>` keeps the machine list, settings and sign-ins
  somewhere else, for portable use or for running a test build beside a live one.

## Licence

MIT. See [LICENSE](LICENSE).
