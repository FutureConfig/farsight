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
  <img src="https://img.shields.io/badge/C%2B%2B23-Win32%20%2B%20Direct2D-00599C?logo=cplusplus&logoColor=white" alt="C++23, Win32 and Direct2D">
  <img src="https://img.shields.io/badge/single%20exe-about%202.2%20MB-1FD5FF" alt="Single exe of about 2.2 MB">
  <img src="https://img.shields.io/badge/licence-MIT-6DFF45" alt="MIT licence">
</p>

<p align="center">
  <img src="docs/screenshot.png" alt="Farsight watching four machines. The selected one, a streaming PC, shows CPU, a small graph for every logical processor, memory, two GPUs with separate lines for 3D, decode, encode and copy work, disk, network and a process list.">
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
  tray icon. A 660 KB helper is copied to `%TEMP%` over SSH on first connect,
  runs only while you are watching, and exits the moment you stop.
- **The GPU, properly.** Load, VRAM and temperature for every adapter, with a
  separate line for each kind of work: 3D, compute, video decode, video encode,
  copy. You can see at a glance that the encoder is busy but 3D is idle.
- **Who is using the disk and the network.** A Files view lists the files each
  disk is reading and writing right now. Sort it by disk or by controller, and
  the one that is saturated comes first, with the files that keep it busy under
  it. The process list has separate columns for file I/O and network traffic,
  so "what is hammering the drive?" and "what is uploading?" have one-glance
  answers.
- **Who it is talking to.** A Connections view lists every open TCP connection
  and every listening port with the program that owns it, whether a port
  answers on any address or only on the machine itself, and how much each
  connection is carrying.
- **Which process, exactly.** Each `svchost.exe` row names the service inside
  it. Resting on any process shows its command line, the account it runs as,
  when it started and what started it. There is a column for the video memory
  each process holds.
- **Hardware that is quietly holding the machine back.** A Health view checks
  what never shows up as load: a graphics card or SSD running on half its PCIe
  lanes, Resizable BAR switched off, a 2.5 GbE adapter that settled for 1 Gbps,
  a USB 3 dock stuck at USB 2 speed, memory below its rated speed, drive wear
  and SMART warnings, hardware error records, packets being resent and by which
  program. It says nothing until something is wrong; then the panel concerned
  gets an amber chip.
- **Arranged your way.** Every pane can be dragged somewhere else by its
  heading, and the others make room as it goes, so you see the result before
  you let go. Panes can also be resized by the gap between them, hidden, or
  stacked as tabs. Put the Files view under the machine list and keep Processes
  and Health side by side; the arrangement scales with the window and is
  remembered.
- **Built for HDR.** A native scRGB swap chain, not a web view. Graph lines climb
  into your display's headroom as load rises, and accent colours reach beyond
  sRGB. On an SDR display it simply looks sharp.
- **Smooth, and cheap.** Graphs scroll at your monitor's refresh rate from cached
  GPU geometry, for a fraction of a millisecond of CPU per frame.
- **Small.** One executable of about 2.2 MB. No installer and no runtime, and it
  [updates itself](#updates) when you say so.
  [Usage statistics](#usage-statistics) are anonymous, and you can switch them off.

## See it in ten seconds

No second PC handy? Demo mode fills the app with four invented machines:

```powershell
.\farsight.exe --demo
```

<table>
  <tr>
    <td width="50%"><img src="docs/screenshot-forge.png" alt="A 64-thread workstation with two GPUs under compute load"></td>
    <td width="50%"><img src="docs/screenshot-files.png" alt="A file server with the Files view sorted by disk. Disk 3 comes first, in amber: 100% active, 176 ms response. Under each disk are the files being read or written there, the process responsible, and read and write rates"></td>
  </tr>
  <tr>
    <td align="center"><sub>64 threads, each with its own graph, and two GPUs side by side</sub></td>
    <td align="center"><sub>The Files view, sorted by disk: the saturated one first, and what keeps it busy</sub></td>
  </tr>
  <tr>
    <td width="50%"><img src="docs/screenshot-connections.png" alt="A file server with the Connections view open: each open connection with the process that owns it, the remote address and port, the local port and how much it is carrying"></td>
    <td width="50%"><img src="docs/screenshot-process.png" alt="The process list with the pointer resting on a row: a tooltip gives the process's account, when it started, its command line, thread and handle counts and its connections. Each svchost.exe row names the service inside it, and a VRAM column shows video memory per process."></td>
  </tr>
  <tr>
    <td align="center"><sub>The Connections view: who a machine is talking to, and through which program</sub></td>
    <td align="center"><sub>Rest on a process to see what it is; every <code>svchost.exe</code> names its service</sub></td>
  </tr>
</table>

<p align="center">
  <img src="docs/screenshot-health.png" width="720" alt="The Health view for a file server: PCIe link and health for each drive, one drive in red because SMART predicts failure, network link speed and error counters, and a note that a restart is pending. The disk panel and the CPU panel carry matching chips.">
</p>

<p align="center"><sub>The Health view: one drive is about to fail and a restart is waiting; everything else is fine</sub></p>

<p align="center">
  <img src="docs/screenshot-layout.png" width="720" alt="The same window rearranged: the Files view sits under the machine list, the logical processors are drawn as a heat map, and Processes, Connections and Health share the right-hand pane as tabs.">
</p>

<p align="center"><sub>Rearranged by dragging: Files under the machine list, processors as a heat map</sub></p>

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
[latest release](https://github.com/FutureConfig/farsight/releases/latest). That
one file is the whole program; put it anywhere. From then on Farsight tells you
when there is a newer version and can [update itself](#updates).

The exe is not code-signed yet, so Windows SmartScreen will warn the first time
you run it (*More info*, then *Run anyway*). If you would rather not trust a
download, build it yourself: with the MSVC C++ build tools, 14.52 or later
(Visual Studio 2026 or its standalone Build Tools), and the Windows SDK,
10.0.28000 or later, installed,

```powershell
git clone https://github.com/FutureConfig/farsight.git
cd farsight
.\build.cmd
```

produces `build\farsight.exe`.

**2. Run it.** This PC is listed straight away.

**3. Add another machine.** Click **+ Add machine**, then **Copy SSH setup
command**. Paste that into PowerShell (as administrator) on the other PC, once.
It switches on Windows' own OpenSSH server and authorises your key; it prints
the name to type back into Farsight. That is the entire setup.

<p align="center">
  <img src="docs/screenshot-add-machine.png" width="720" alt="The Add a machine panel, with a name field, a choice of SSH or WinRM, and buttons that copy a setup command">
</p>

Full details, the WinRM alternative, what each command changes and how to undo
it are in **[docs/SETUP.md](docs/SETUP.md)**.

## Using it

| To | Do this |
| --- | --- |
| Switch machine | click its card, or Up / Down / Tab |
| Add a machine | **+ Add machine**: a name, IP address or `user@name` (add `:port` if it is not the usual one), then Enter |
| Remove a machine | hover its card and click **×**, or select it and press Delete; the app asks first |
| Reconnect, choose SSH or WinRM, WinRM trust and sign-in | hover the card and click **…**, or right-click it |
| See how a machine is connected | the **SSH** or **WinRM** tag on its card |
| Move a pane | drag it by its heading. The other panes make room as it goes and show what letting go would give: laid over another pane it trades places with it, further to the side or further down it sits beside or below it, and at the edge of the window it gets a full row or column. Esc, or letting go outside the window, puts it back |
| Resize panes | drag the gap between them |
| Show two lists at once | drag the **FILES**, **CONNECTIONS** or **HEALTH** title out of the list pane, for example to the bottom of the machine list; drag it back onto the titles of a list to make it a tab again |
| Hide a pane, or bring one back | right-click any pane, or **Settings** |
| Go back to the original arrangement | **Settings**, then **Reset layout** |
| Change the time window or sample rate | controls at the top right (30 s to 5 min, 2 to 20 Hz) |
| Tune HDR intensity | click the HDR chip: off / subtle / vivid / max |
| Inspect a moment | hover any graph, or any processor's tile |
| See the processors as a heat map | right-click **LOGICAL PROCESSORS**, or **Settings** |
| Sort processes | click a column header; wheel to scroll |
| See what a process is | rest the pointer on its row: command line, account, when it started and what started it, the services it hosts, its connections. A `svchost.exe` row names its service beside it |
| See which process holds the video memory | sort by the **VRAM** column. In a narrow pane the least useful columns give way, and their figures move to the row's tooltip |
| See which files the disks are busy with | click **FILES** beside **PROCESSES**; hover a row for the full path and the disk it is on |
| Find a saturated disk or controller | in the Files view, sort by **Disk** or **Controller**: the hardest-working one comes first, with the files that keep it busy under it. Its bar turns amber at 90%; hover its heading for all the figures |
| Sort the files | click a column header; a third click, or **Activity**, goes back to the busiest lately first |
| See who is using the network | sort by the **Net** column |
| See what a machine is connected to | click **CONNECTIONS**: each open connection with its process, busiest first. Hover a row for both ends and the process; right-click to end the process |
| See what a machine answers on | **CONNECTIONS**, then **Listening**: each port with its process, and whether it answers on any address or only on the machine itself |
| See whether a disk is keeping up | the response time in the corner of the disk graph: how long a transfer takes on the busiest disk |
| See whether a machine is short of memory | the hard faults figure in the corner of the memory graph: memory being read back from disk |
| End a process | right-click its row; the app asks first |
| See what memory is doing | on the graph, the blue band above the in-use line is the standby cache; the bar under it splits memory into in use, modified, standby and free (hover it for what each means) |
| Empty the standby cache | **Clear standby** under the memory graph; the app asks first |
| Check the hardware | click **HEALTH** beside **PROCESSES**; the number beside it counts what needs a look |
| Find out why a panel has an amber or red chip | click the chip |
| Quieten the chips | **Settings**: warnings only, or off |
| See the network link speed | it is beside the **NETWORK** title |
| See every USB device, its link speed, the power it asks for and the bus time it holds | in the Health view, rest on **Connected** under **USB** |
| See what each USB device is moving, and how busy each link is | the same list, and **Traffic** under **USB**: rest on it for each of the computer's ports in use |
| See frame time | F3, or **Settings** |
| Choose what Farsight reports about its own use | **Settings**, then **Usage statistics** |
| Update Farsight | **Install update** on the bar that appears when a newer version is out, or **Settings**, then **Updates** |

The Files view, the Net column, the traffic figure for each connection, USB
traffic, Clear standby, drive health and the name of the program behind resent
packets need an administrator's view of the machine. So do the command line and account of
processes that belong to Windows or to another user. The connections and
listening ports themselves do not.
Remote machines set up the usual way already have it. For this PC, Farsight
offers **Restart as administrator**; without it everything else works as before.

Sorted by disk, a heading in the Files view says how much of the time that disk
is working, how long a transfer takes on it, and what its files add up to. A
hard drive that is active all the time is saturated. A fast SSD can be and
still have room, so go by its response time as well. The shading behind a file
is its share of the disk's load, counted in time rather than bytes: small
scattered transfers can keep a hard drive busier than one large file does. A
file on a striped or mirrored volume stands under each of its disks. Sorted by
controller, a heading gives the average over its disks, because Windows does
not time the controller itself, and how much of the controller's PCIe link they
take up, where that is known.

In the Health view a green row is fine. Amber is worth a look. Some amber rows
may be deliberate or harmless: memory below its rated speed, a network adapter
linked slower than it can go, a restart waiting. Others cost performance: a
device on fewer PCIe lanes than it has, adapter errors climbing, a link that
keeps dropping, a drive near the end of its rated life. That second kind also
puts a dot on the machine's card. Red should not wait: a drive SMART expects to
fail, or hardware errors the machine could not correct. Every row that is not
green says what usually causes it.

Clear standby drops the file data Windows is keeping in otherwise idle memory.
That memory already counts as available, so it does not give programs more
room, and the machine reads those files from disk again afterwards. It is there
for the cases where it does matter: a cold-cache benchmark, or a workload that
stutters because the cache is not given up fast enough.

Window position, the arrangement of the panes, time window, sample rate, HDR
level and sort order are remembered in `%APPDATA%\Farsight\settings.ini`; the
machine list is in `hosts.txt` beside it. **Settings** has a button that opens
the folder. `telemetry.ini` there holds your usage-statistics choices, the
random install id and, with detailed usage on, the counts of the current run;
`telemetry-log.jsonl` lists every event that was sent.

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
        A["farsight-agent.exe<br/>660 KB, in %TEMP%,<br/>alive only for the session"]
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
| Memory | `GetPerformanceInfo`; the memory lists from `NtQuerySystemInformation`, once a second | in use, commit, and how the rest divides into modified, standby and free |
| GPU load, VRAM, temperature | `D3DKMTQueryStatistics`, `D3DKMTQueryAdapterInfo` | the same kernel statistics Task Manager reads. Each kind of work is the busiest engine of that kind; the headline figure is the busiest engine overall. Engine queries call into the display driver (0.1 to 0.8 ms each), so busy engines are read every sample and idle ones about once a second |
| Disk | `IOCTL_DISK_PERFORMANCE` per physical drive | read and write rate, active time, and response time: the time spent on transfers divided by how many there were, over the last second or so |
| Network | `GetIfEntry2` over physical adapters | |
| Processes | `NtQuerySystemInformation`, once a second | CPU, private working set, GPU, and I/O: the bytes a process reads and writes through file and pipe handles. Hard faults per process, and added up for the machine |
| Video memory per process | `D3DKMTQueryStatistics`, per process and memory segment | dedicated memory the process has committed, over every adapter |
| Who a process is | its token, `NtQueryInformationProcess` (command line), the service control manager | read once when a process is first seen. Windows withholds the account and command line of protected processes, and of other users' processes from a standard user |
| Connections and listening ports | `GetExtendedTcpTable`, `GetExtendedUdpTable`, every two seconds | needs no special rights. A UDP row is a port a program has bound. Windows lists the two ends of a connection, not which of them opened it |
| Traffic per connection | kernel event trace (the addresses and ports on each TCP and UDP send and receive) | needs an administrator token. UDP traffic is totalled per program and port |
| Network per process | kernel event trace (TCP and UDP send and receive) | needs an administrator token; bytes sent plus received, loopback included |
| Files | kernel event trace (disk transfers, with file names) | needs an administrator token. These are transfers that reached a physical disk, credited to the process whose thread issued them. The trace also says which disk each one went to and how long it took; a file's share of a disk's load is its part of that time. Listed are the 48 files that moved the most and the 12 that took the most time on each disk; the rest is added up by process, and shown when you sort by disk or by controller. Windows writes cached data out later from the System process, and reads ahead from it, so System appears here for work done on other programs' behalf, exactly as in Resource Monitor; the file name tells you whose it is. Reads served from the cache never reach a disk and are not listed |
| Controllers | the device tree and each controller's current PCIe link (`CM_Get_Parent`, `DEVPKEY_PciDevice_*`), read once per connection | the nearest storage controller above a disk; for a USB drive, the USB controller. The share of the link is what its disks move in the busier direction, set against what the link carries once encoding and packet headers are taken off. It is left out for USB controllers, and where the link Windows reports is not a real one: on parts built into an AMD processor or chipset, and in virtual machines |
| USB traffic | the same session, with the USB host controller extension's provider (`Microsoft-Windows-USB-UCX`): the device and size of each finished bulk, interrupt and isochronous transfer | needs an administrator token. Bytes each device moved, each way, over the last few seconds; a hub's figure is everything below it. Control transfers (setup and status requests) are left out. USB 3 controllers only, which every PC since about 2012 has |

A full sample costs the watched machine about 2 ms, so even 20 Hz is a few
percent of one core. Beyond that the GPU driver queries are the limit, not
anything in this program.

### What the Health view checks

Network rows are refreshed every five seconds, the rest once a minute.

| Check | Source | Flagged when |
| --- | --- | --- |
| Network link speed, errors, discards, link drops | `GetIfTable2`, per physical adapter | the link is down, below 1 Gbps on a wired adapter, slower than it was earlier in the session, or slower than the adapter's own name says it can go; errors rose in the last minute; the link dropped while you were watching |
| TCP retransmits | `GetTcpStatisticsEx`, IPv4 and IPv6, over 30 seconds; the program responsible from the kernel event trace | 2% or more of segments are being resent, on a connection busy enough for that to mean something |
| PCIe link of GPUs, drive controllers and network adapters | the device's current and maximum link speed and width (`DEVPKEY_PciDevice_*`) | fewer lanes than the device has. A lower speed alone is only noted, and not at all for an idle graphics card, which lowers its own link speed to save power |
| Resizable BAR | the largest memory window Windows assigned the GPU | the window is under 1 GB on a card with more than 4 GB of VRAM. This is inferred: Windows has no direct "Resizable BAR is on" reading |
| Drive health | NVMe health log, `IOCTL_STORAGE_PREDICT_FAILURE`, the drive temperature property | SMART predicts failure, the drive reports degraded reliability or read-only mode, spare capacity is low, it logged unrecovered errors, or it has used 90% of its rated life. Needs an administrator token. A drive that is asleep is left asleep |
| AMD RAID arrays (only on a machine with an AMD RAID device in use; nothing about RAID appears anywhere else) | each NVMe member's PCIe link from Device Manager's database; array and disk state from RAIDXpert2's own `rcadm -M -qa`, if RAIDXpert2 is installed | a member is on fewer lanes than it has; an array is Critical or Offline; a disk is Failed; a rebuild or check is running. The array and disk state need an administrator token |
| Memory modules | SMBIOS memory device records | the modules run below the speed they report as rated, which usually means the XMP or EXPO profile is off |
| CPU speed limit | `CallNtPowerInformation` | Windows is holding the processor below its rated frequency (power plan, thermal limit or firmware) |
| Hardware errors | WHEA records in the System event log since boot | any are logged; red if one could not be corrected |
| Settings | registry and power API | a restart is pending, or a power-saving plan is active. Memory integrity and GPU scheduling are shown for reference |
| Devices | every present device's status in Device Manager's database (`CM_Get_DevNode_Status`) | a device has a problem code: it cannot start, its driver is missing or blocked, and so on. A device switched off on purpose is not counted |
| USB | each hub driver's record of its ports (`IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX` and its V2 form, the port connector properties); each device's configuration descriptor, read once | a device that can do USB 3 linked at USB 2 speed, with the likely cause; for a dock or hub, everything on it is said to be limited to that speed. A 10 Gbps device held to 5 Gbps is noted. A port switched off for drawing too much current is red. Not enough power, not enough bandwidth, a device that would not start and hubs nested too deep are amber, and so is a hub whose devices' streams hold most of its link. A USB drive's link speed also appears beside it under Storage. With an administrator token, a link held back also says what it carried over the last minute, so you can tell whether the limit is costing anything; traffic itself never raises a flag |
| Driver versions and BIOS | the driver version, date and provider of each graphics card, network adapter and storage controller; the firmware's BIOS record | never: shown for reference. NVIDIA's version is also given in NVIDIA's own numbering |

Resting on **Connected** under USB lists every device by controller and hub,
with its link speed, the most current it says it will draw and the bus time
its audio, video and input streams hold. Windows XP showed much the same on
Device Manager's hub **Power** and controller **Advanced** tabs. Those pages
belonged to the USB 2 driver stack; USB 3 controllers have used a new one since
Windows 8, which never registered them, and the old requests behind them now
return placeholder figures. Neither figure is a measurement, then or now: no
PC USB port can measure the current a device draws, so Windows only learns of
power when a port cuts a device off. USB-C ports can agree 1.5 or 3 A with a
device without Windows being told.

Traffic is different: the USB 3 driver stack logs the size of every transfer
it finishes to an event trace. Run as an administrator, Farsight counts those
bytes per device and shows them in the same list, each with how busy its link
is: the share of what a link carries in practice, about 40 MB/s at 480 Mbps
(both ways together), 450 MB/s at 5 Gbps and 1 GB/s at 10 Gbps (each way). The
**Traffic** line gives the total and names the busiest link.

### Rendering

- A flip-model swap chain in `R16G16B16A16_FLOAT` (scRGB), drawn with Direct2D.
- Neutral UI sits at the system's SDR white level; accents use the headroom
  above it and are pushed toward Rec.2020 primaries. On SDR the same code stays
  in range.
- Two layers. Panels, text and the process table are cached and repainted only
  when data or input changes. Graphs, the processor tiles and meters are drawn every
  vsync from cached GPU geometry that is merely translated, so scrolling is
  smooth for well under a millisecond of CPU per frame.
- Input is handled on the window thread and rendering on its own thread, so
  moving or resizing the window never stalls the graphs.

## What it does to your machines

A tool that copies a program to other computers should be plain about it.

- **On a watched PC:** one file, `%TEMP%\farsight-agent-<hash>.exe`. It runs only
  during a session, reads performance counters, and does two things only when
  you ask: end a process, and empty the standby cache. It opens no ports and
  survives no reboot. Older copies are removed when a newer build is deployed.
- **For the process list and the Connections view** the agent reads each
  process's command line and account, the list of running services, and
  Windows' tables of connections and bound ports. A command line can hold
  whatever was typed on it, passwords included. All of it goes to your viewer
  over the session you opened and nowhere else; none of it is in the usage
  statistics.
- **For the Health view** the agent also reads, and only reads: device
  properties from Device Manager's database, each drive's health log and
  temperature, the firmware's memory module table, hardware error records
  in the System event log, and each USB hub's record of its ports. It changes
  no setting and does not wake a sleeping drive. One request reaches USB
  devices themselves, for the power each asks for; it can wake a device that is
  asleep, so it is made once per device in a session and remembered.
- **On a machine with an AMD RAID device in use and RAIDXpert2 installed**,
  an agent running as an administrator runs RAIDXpert2's command-line tool
  (`rcadm.exe -M -qa`, a query) from its folder under Program Files every two
  minutes and reads what it prints. On every other machine it is never run,
  and nothing else on any machine is ever started.
- **While it runs as an administrator**, the agent also starts a Windows event
  trace session named `Farsight-IO-<pid>` (disk transfers with the disk, size
  and duration of each, file names, TCP/UDP byte counts with the addresses and
  ports at each end, thread start and exit, and the size of each USB transfer
  with the device it was for). That is where the Files view, the Net column,
  each connection's traffic and USB traffic come from. Nothing is written to
  disk and no file, packet or USB data is read. The session is stopped when the
  agent exits. If the agent is killed instead, the session stays until the next
  Farsight session on that PC (which stops leftovers) or a reboot;
  `logman stop Farsight-IO-<pid> -ets` ends it by hand.
- **To get in:** the setup command adds one line (your public key) to that PC's
  `administrators_authorized_keys`, or turns on PowerShell remoting. Both are
  reversible; `setup/Enable-FarsightTarget.ps1 -Undo` does it.
- **On your PC:** a machine list, view settings and any WinRM sign-ins you chose
  to save, all under `%APPDATA%\Farsight`. An SSH key is created only if you had
  none, and only after asking.
- **To the internet:** only the viewer's own [usage statistics](#usage-statistics),
  which are anonymous and can be switched off, and its [update check](#updates),
  which can be too. A watched PC sends nothing anywhere but back to your viewer.
  There is no account and no cloud service. The source is all here.

Security software may still object: pushing and running an executable remotely
is the same shape as tools it is right to be wary of. If a helper is quarantined,
the machine's card says the agent could not be copied or started.

## Updates

When it starts, and once a day while it runs, Farsight asks GitHub for this
repository's latest release. That is one request to `api.github.com`, carrying
Farsight's version and nothing else (GitHub sees the address it comes from, as
it does for any visit). A newer version is only offered, in a bar along the
bottom of the window, with **What's new** for its release notes; **Not now**
puts the bar away until Farsight next checks. Nothing is downloaded until you
click **Install update**. Then Farsight:

- asks GitHub again, so it installs the latest release as it stands then;
- downloads that release's `farsight.exe` into the folder the running copy is in;
- checks the download against the release: the size GitHub lists, the SHA-256
  checksum published beside it as `farsight.exe.sha256`, that it is a Windows
  program, and the version written inside it;
- renames the running copy `farsight.exe.old`, gives the download its name and
  restarts. Your machines, settings and sign-ins carry over, a note says which
  version it was updated from, and the new copy deletes the old one.

If a check fails, nothing is replaced, the download is deleted and the bar says
why. A copy that cannot replace itself offers the release's download page
instead. That is a copy in a folder it cannot write to, such as Program Files
without administrator rights, or one built from source, which is yours to
rebuild.

Versions before 0.5.0 cannot update themselves: download the latest release by
hand once.

**Settings**, then **Updates**, has the switch for the daily check, **Check
now** and a link to every release. With the switch off, Farsight asks only when
you click **Check now**, and so does the demo. Where it asks is not in the code:
it is the `update_url` line of [`farsight.params`](farsight.params). Empty that
value and the build never asks at all.

## Usage statistics

Farsight tells its author how many people use it and what they use it for. It
comes in two kinds, both anonymous and both sent by the viewer to
[Aptabase](https://aptabase.com), an analytics service that works out a country
and region from the connection and keeps a visitor hash that changes daily, but
does not store your IP address. **Settings**, then **Usage statistics**, has a
switch for each, and **See what has been sent** opens a local log of every
event (each line marked `basic` or `detailed`). Every event and every value
either kind can send is listed in [docs/STATISTICS.md](docs/STATISTICS.md).

<p align="center">
  <img src="docs/screenshot-usage.png" width="720" alt="The Usage statistics dialog, with a switch for the install count and one for detailed usage. Along the bottom of the window is the bar that asks about detailed usage once.">
</p>

**Install count (on unless you turn it off).** `app_started` when Farsight
starts and `app_active` once a day while it runs. They carry Farsight's version,
the Windows version and build, the processor architecture, your Windows language
and region setting (such as `en-US`), a **random install id** made once on your
PC (so one install is not counted twice), how many times Farsight has been
started, the week it was first run and the days since, whether it was started as
the demo, and whether detailed usage is on.

**Detailed usage (off unless you turn it on).** Farsight asks once, in a bar
along the bottom of the window, and asks again if a new version covers more than
you agreed to. Saying yes adds:

| What is sent | What it is for |
| --- | --- |
| **What a run was for**, worked out from what was done in it: ending a process, freeing memory, finding a busy process, tracing disk activity or connections, checking hardware, setting up a machine, checking on several, or keeping watch from a second screen | knowing what people come to Farsight to do |
| **The views**: which were in sight and for how long, whether you were working in them, what the lists were sorted by, and clicks that did nothing | seeing which views earn their place and which are puzzling |
| **Whether it worked**: a process that ended or did not, standby memory that was cleared or was not, a machine that connected and how long that took, or why it could not be reached, as one of a fixed list of reasons | knowing what to fix first |
| **The features you use** and how often, and tries at something Farsight does not have, such as Ctrl+F | knowing what is missing |
| **How it is set up**: the settings and layout and when you change them, how many machines are in the list, and whether they connect over SSH or WinRM | choosing better defaults |
| **This PC**: processor count, memory, screens, whether Farsight is elevated, and the kind of folder it runs from (Downloads, Desktop, Program Files, not the path) | knowing what it has to run on |
| **Updates**: a change of version, and the step and the reason when one could not be installed | knowing that updates work |

Most of this goes out as a summary when Farsight closes, or at the end of the day
if it is left running. A demo run sends that it was a demo and nothing about what
was done in it.

**Never sent, in either kind:** the name or address of any machine, yours or the
ones you watch; user names; process names; file names or paths; anything you
type; any reading taken from a machine. A value is a number, a yes or no, or a
word that is written out in the code, and the compiler refuses any other text.
The only exceptions are made in [`src/telemetry.cpp`](src/telemetry.cpp): the
random id, version numbers, the week of the first run and the size of the screen.
At most 150 events a day leave one install. The agent on a watched PC contains
none of this code.

Turning a switch off stops that kind at once and discards anything still
waiting to be sent. A copy you build yourself reports to the same Aptabase app,
marked as a test build while it runs from its `build` folder. The key is not in
the code: it is the `aptabase_key` line of [`farsight.params`](farsight.params).
Empty that value and the build has no usage statistics at all, and says so in
the dialog.

GitHub also shows the repository's owner anonymous download counts for each
release and two weeks of visit counts, as it does for any public repository.

## Status

Farsight is young. What has been exercised on real hardware:

- SSH end to end: deploy, 10 and 20 Hz, End process, clean exit, explicit ports.
- Automatic fallback from SSH to WinRM, and WinRM error reporting.
- Adding and removing machines in the app, both copy-setup buttons, the GPU
  work breakdown.
- The Files view, per-process network traffic and the memory breakdown over
  SSH, on Windows 11 and Windows Server 2025.
- The Health view's readings on three machines, two of them over SSH: NVIDIA
  and AMD graphics, NVMe drives, sixteen drives behind storage controllers,
  2.5 and 10 GbE adapters. On one of them, resent packets were attributed to
  the right process.
- Moving, resizing, tabbing and hiding panes, the heat map and the settings
  panel, against invented machines and with three real ones connected.
- The PCIe link of each member of an AMD NVMe RAID array, on one machine.
- On one PC, as a standard user: the connections and listening ports, the
  service names, command lines, accounts and start times, video memory per
  process, disk response time, hard faults, and the driver, BIOS and device
  rows of the Health view.
- On the same PC, as an administrator: traffic per connection. Each
  connection's figure landed on the right row and matched its process's Net
  figure, and over two downloads of known size the trace counted the bytes to
  within half a percent (the difference is encryption and headers).
- On the same PC, as a standard user: the USB rows. A USB-C dock whose USB 3
  link was not up was flagged, with the seven devices behind it; the two USB
  drives showed their link speeds under Storage; the hover listed every device
  by controller and hub, the two halves of a USB 3 hub were recognised as one
  and left alone, and the dock's inner hubs were not reported again.
- On the same PC, with the dock moved to a port where its USB 3 link came up
  at 10 Gbps: no flag. That dock's USB 2 and USB 3 hubs are separate chips
  that number their ports differently, so the two halves of each hub inside it
  were paired the way Windows pairs them, by the device container they share.
- On the same PC, as an administrator: USB traffic. While a USB drive was read
  at 17.9 MB/s, the trace counted every byte read plus the drive's 13-byte
  status reply to each request, and nothing else; the drive's line and the
  Traffic line showed 17.8 MB/s, 45% of its USB 2 link, and the dock held to
  USB 2 was said to have carried almost nothing meanwhile.
- On the same PC, as an administrator: the Files view by disk and by
  controller. While a test program read small pieces from all over one file and
  wrote two others at a set pace, the files it wrote showed the pace they were
  set to, and the disk's heading agreed with the disk graph. The small reads
  came first: fewer bytes than the writes, but 95% of the disk's load.

What has not, yet:

- **The Files view with several disks busy at once, or one that is truly
  saturated.** That has only been drawn from invented machines, and the adding
  up checked with made-up transfers. The same goes for keeping the name of a
  file that is deleted right after it was written.

- **The new readings over SSH and WinRM**, and a device with a problem code:
  those have only been drawn from invented machines.

- **Most of the Health view's warnings.** Those three machines are healthy. A
  2.5 GbE adapter linked at 1 Gbps and an idle card at reduced link speed were
  seen for real; a failing drive, a device on too few lanes, hardware error
  records, a dropping link and a pending restart have only been drawn from
  invented data. So have the USB faults (overcurrent, not enough power or
  bandwidth, a device that would not start), a hub whose streams fill its link,
  and a 10 Gbps device held to 5 Gbps. The thresholds are first guesses.

- **AMD RAID array and disk state.** Reading RAIDXpert2's report was written
  from AMD's description of it (RAID User Guide 53987) and tried on made-up
  reports, not yet on a real one. `farsight-agent.exe --raidparse <file>` shows
  what Farsight makes of a saved `rcadm -M -qa` report; if it gets yours wrong,
  that file is what a bug report needs (it contains drive serial numbers).
- **Usage statistics over time.** What is sent, the two switches and the log
  were checked against a stand-in on the same PC, and a test session of an
  earlier version was sent to Aptabase and shown there. The end of a day, a PC
  that sleeps and the daily limits were run on a simulated clock, and have not
  been seen in a real run.
- **Clear standby on a real machine.** The button, the dialog and the readout
  are tested against invented machines, and real ones report that they allow
  it; the call itself has not been made on one.
- **Restart as administrator**, the button. What it leads to, the Files view
  for the PC Farsight itself runs on, has been seen working in a copy started
  as an administrator by other means.
- **A complete WinRM session against a real machine.** The viewer side of that
  path is tested against a local stand-in; the remoting script, the TrustedHosts
  prompt, the sign-in dialog and `Enable-FarsightTarget.ps1` are syntax-checked
  but have not been run. Treat WinRM as experimental and please report how it
  goes.
- Non-NVIDIA discrete GPUs, more than two GPUs, ARM64 targets.

Known gaps: the disk and network graphs are totals (the busiest disk is named);
disk work Windows does later on a program's behalf is listed under System; and a
disk plugged in while Farsight is watching has its files listed, but not how
busy it is until Farsight connects again.

Not in the Health view: the adapter error counts are what the driver reports
to Windows, not the physical-layer counters (CRC and symbol errors, cable
diagnostics) that only vendor tools expose; Wi-Fi signal strength and duplex
are not shown; CPU temperature needs a kernel driver and is not read; SATA
drives report pass or fail, not individual SMART attributes; drives behind
some RAID and USB bridges report nothing (AMD RAID arrays are the exception,
where RAIDXpert2 is installed); and the current a USB device actually draws,
which no PC port measures.

## Building and layout

`build.cmd` builds everything; `build.cmd dev` writes `build\farsight-dev.exe`
instead, so a copy of Farsight that is already running does not block the build.
A full build also writes `build\farsight.exe.sha256`. A release carries both
files, under those names, because they are what an update looks for. The
version number lives in `src/version.h`; `src/farsight.manifest` repeats it.

| File | Purpose |
| --- | --- |
| `src/proto.h` | wire format shared by agent and viewer |
| `src/collector.cpp` | all sampling code (used in-process for this PC, and by the agent) |
| `src/iotrace.cpp` | the event trace behind the Files view, per-process network traffic and USB traffic |
| `src/health.cpp` | the hardware checks behind the Health view |
| `src/agent.cpp` | the remote agent: sample, write frames to stdout |
| `src/model.h` | per-machine history and the SSH and WinRM connection threads |
| `src/app.cpp` | window, HDR renderer, UI |
| `src/telemetry.cpp` | the viewer's anonymous usage statistics: the two switches, the limits and the sending (not part of the agent) |
| `src/usage.cpp` | what detailed usage counts and how a run is summed up (not part of the agent) |
| `docs/STATISTICS.md` | every event and value the usage statistics can send |
| `src/update.cpp` | the viewer's update check and self-update (not part of the agent) |
| `src/version.h` | the version number, for the exe's version resource, the update check and usage statistics |
| `src/params.h` | reads the copy of `farsight.params` packed into the exe |
| `farsight.params` | configuration kept out of the code: the Aptabase key, the privacy link and where updates come from. The build packs it into the exe |
| `src/demo.h` | the invented machines behind `--demo` |
| `setup/Enable-FarsightTarget.ps1` | prepares a PC to be watched (SSH or WinRM), with undo |

Handy when something misbehaves:

- `farsight-agent.exe --dump` prints one machine's readings as text.
- `farsight-agent.exe --iodump` (as administrator) prints ten seconds of the
  disk, network and USB trace.
- `farsight-agent.exe --healthdump` prints the Health view's checks as text
  (as administrator for drive health and RAID state).
- `farsight-agent.exe --whodump` prints who each process is (account, command
  line, services) and the connection table.
- `farsight-agent.exe --raidparse <file>` prints what the Health view makes of
  a saved RAIDXpert2 report.
- `FARSIGHT_LOG=<file>` records every ssh, scp and WinRM attempt and how it ended.
- `FARSIGHT_DATA=<folder>` keeps the machine list, settings and sign-ins
  somewhere else, for portable use or for running a test build beside a live one.
- `FARSIGHT_TELEMETRY_URL=http://127.0.0.1:<port>` sends usage statistics to a
  stand-in on this PC instead of Aptabase (only a local address is accepted),
  and `FARSIGHT_TELEMETRY_DEBUG=1` marks them as coming from a test build, which
  Aptabase keeps apart from real use. A copy run from a `build` folder is marked
  that way by itself.
- `farsight.exe --selftest-update <file>` asks for the latest release once, as
  the daily check does, and writes what came back to `<file>`, including whether
  this copy could replace itself. Nothing is downloaded.
- `FARSIGHT_UPDATE_URL=http://127.0.0.1:<port>/<path>` asks a stand-in on this
  PC for the latest release instead of GitHub (only a local address is accepted).

## Licence

MIT. See [LICENSE](LICENSE).
