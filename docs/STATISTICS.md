# Usage statistics: every event and value

Farsight's [usage statistics](../README.md#usage-statistics) come in two kinds:
an install count, which is on unless you turn it off, and detailed usage, which
is off unless you say yes. This page lists everything either of them can send.
What your copy did send is in `telemetry-log.jsonl` in the settings folder
(**Settings**, **Usage statistics**, **See what has been sent**).

An event is made of numbers, yes or no, and words from the lists below. The code
cannot send any other text: an event only takes text that is written out in the
source, and the compiler refuses anything typed, read from a machine or put
together while Farsight runs (`telemetry::Word` in
[`src/telemetry.h`](../src/telemetry.h)). The few exceptions are made in
[`src/telemetry.cpp`](../src/telemetry.cpp) and nowhere else: the random install
id, version numbers (digits and dots), the week of the first run and the size of
the screen.

Every event also carries what Aptabase asks of any app: Farsight's version, the
Windows version, the Windows language and region setting, the processor
architecture, a number for the session, and whether it came from a test build.

## The install count

| Event | When | What it carries |
| --- | --- | --- |
| `app_started` | Farsight starts | `install_id` (random, made once on your PC), `launch` (`normal` or `demo`), `first_run`, `launches_total`, `install_week`, `days_since_install`, `windows` (`10`, `11` or `server`), `os_build`, `arch` (`X64`, `X86` or `Arm64`), `detailed_stats` (whether detailed usage is on) |
| `app_active` | once a day while it runs | `install_id`, `days_since_install` |

## Detailed usage

### When Farsight starts

`app_started` also says:

- **about this PC:** `cpu_threads`, `ram_gb`, `screen`, `monitors`, `dpi_scale`,
  `hdr_display`, and `install_location`, the kind of folder Farsight runs from:
  `downloads`, `desktop`, `documents`, `program_files`, `appdata`,
  `user_folder`, `dev_build` or `other`
- **how it is set up:** `demo`, `elevated` (running as administrator),
  `machines` (how many other PCs are in the list) and the same as a range in
  `other_pcs`, `machines_ssh_only`, `machines_winrm_only`, each setting under the
  names in [Settings](#settings), `custom_layout`, `panes_hidden`, and a
  `..._hidden` for each pane that is

It is sent once more, with `launch` = `consent`, at the moment you say yes.

### When Farsight closes

These sum up a run. A copy that is left running sends them at the end of each
day instead, and one that never got to close (Windows shut down, a crash) has
them sent by the next start.

**`usage_summary`**, one for the run:

| Property | What it says |
| --- | --- |
| `used_for` | what the run was for, as far as it shows: see below |
| `pattern` | `brief` (in view for less than three minutes), `worked_in`, `left_open` (in view, mostly with another program in front) or `mostly_out_of_sight` |
| `top_view` | the view that was worked with most, or `none` if the mouse did no more than pass through |
| `watched` | `this_pc`, `other_pcs`, `both`, `nothing` or `demo` |
| `other_pcs`, `machines` | how many other PCs are in the list, as a range (`none`, `1`, `2_to_5`, `6_to_10`, `11_to_25`, `over_25`, or `demo`) and as a number |
| `machines_online`, `ssh_sessions`, `winrm_sessions`, `connections_lost` | the most that were connected at once, over what, and how often a connection dropped |
| `machines_viewed`, `switches` | how many different machines were on show, and how often you changed between them |
| `minutes_running`, `minutes_visible`, `minutes_front`, `minutes_active`, `minutes_other_pc` | see [Time](#time) |
| `details_read`, `sorts`, `processes_ended` | how often the mouse rested on something that shows its details, a list was sorted, and a process was ended |
| `period` | `run`, `day` (one day of a run that went on past midnight) or `cut_short` (a run that never got to close) |
| `elevated`, `install_id`, `install_age` (`first_day`, `first_week`, `first_month`, `older`), `days_since_install`, `days_used`, `launches_total` | whether it ran as administrator, and how settled this install is |
| `events_left_out` | how many events the [limits](#limits) held back, if any |

`used_for` is the first of these that applies:

| Value | When |
| --- | --- |
| `trying_the_demo` | it was the demo |
| `ending_a_process` | a process was ended |
| `freeing_memory` | standby memory was cleared |
| `setting_up_a_machine` | a machine was added, a setup command copied, or a machine trusted or signed in to for WinRM |
| `checking_on_machines` | you went from machine to machine, and the top view was not a list |
| `finding_a_busy_process`, `tracing_disk_activity`, `tracing_connections`, `checking_hardware`, `reading_the_graphs` | the top view was Processes, Files, Connections or Listening, Health, or one of the graphs |
| `keeping_watch` | none of these, and it was in view for ten minutes or more |
| `quick_look` | none of these, and it was in view for less |
| `not_looked_at` | it was in view for less than five seconds |

**`view_used`**, one for each `view` that was used: `machines`, `cpu`,
`processors`, `memory`, `gpu`, `disks`, `network`, `processes`, `files`,
`connections`, `listening`, `health`. With it go `minutes_visible`,
`minutes_front`, `minutes_active` and `minutes_other_pc`, and how often it was
brought up (`opened`), read (`details_read`), sorted (`sorts`), scrolled
(`scrolls`) and clicked on where a click does nothing (`dead_clicks`). A list also
says what it was sorted by for most of the time (`sorted_by`):

- `processes_by_name`, `processes_by_pid`, `processes_by_cpu`,
  `processes_by_memory`, `processes_by_gpu`, `processes_by_disk_io`,
  `processes_by_network`, `processes_by_video_memory`
- `files_by_name`, `files_by_process`, `files_by_read`, `files_by_write`,
  `files_by_rate`, `files_by_disk`, `files_by_controller`, `files_as_listed`
- `connections_by_process`, `connections_by_address`,
  `connections_by_local_port`, `connections_by_rate`, `connections_as_listed`
- `listening_by_process`, `listening_by_protocol`, `listening_by_port`,
  `listening_by_reach`, `listening_as_listed`

The Files view adds `blocked` = `needs_admin` or `not_available` if that is all it
could say.

**`feature_used`**, one for each `feature` that was used, and how many `times`:

- **machines:** `switch_machine`, `switch_machine_by_key`, `machine_menu`,
  `reconnect`, `remove_machine`, `copy_ssh_setup`, `copy_winrm_setup`,
  `create_ssh_key`, `trust_winrm`, `sign_in_winrm`, `forget_sign_in`
- **panes:** `process_menu`, `health_chip`, `pane_menu`, `resize_pane`
- **dialogs:** `settings`, `settings_folder`, `usage_dialog`, `sent_log`,
  `privacy_details`, `updates_dialog`, `check_for_updates`, `install_update`,
  `update_not_now`, `whats_new`, `release_page`, `all_releases`
- **tries at something Farsight does not have:** `tried_typing`, `tried_find`
  (Ctrl+F) and `tried_copy` (Ctrl+C), with no dialog open. Only that it was
  tried, never what was typed

### As it happens

| Event | What it says |
| --- | --- |
| `process_ended` | `result`: `ended`, `still_running` after half a minute, `cancelled`, or `unknown` (the machine was gone, or Farsight closed first). `sorted_by`: what the list was sorted by, as above. `machine`: `this_pc` or `other_pc`. Never which process |
| `standby_cleared` | `result`: `cleared`, `no_change`, `cancelled`, `needs_admin` or `unknown`; `machine` |
| `restart_as_admin` | `result`: `agreed` or `declined`; `from`: `files`, `settings` or `standby` |
| `add_machine` | how the dialog was left. `result`: `added`, `already_listed` or `cancelled`; `connect_using`: `automatic`, `ssh` or `winrm`; `setup_command`: which was copied on the way, `none`, `ssh`, `winrm` or `both`; `name_refused`: whether something was entered that is not a name; `minutes` |
| `first_connection` | a machine just added has answered. `over`: `ssh` or `winrm`; `failed_tries`, `minutes`, and what was wrong before that in `ssh_before` and `winrm_before` |
| `first_connection_failed` | a machine just added has not: `ssh` and `winrm`, each with a reason from the list below. Sent again only if the reason changes |
| `connect_failed` | the same for machines that were in the list already, once a run for each reason |
| `setting_changed` | `setting`, its new value under that name, and `from`: `header`, `settings`, `keyboard`, `pane_menu`, `machine_menu` or `updates_dialog`. Clicking through several counts as the one it ends on |
| `layout_changed` | `change`: `moved`, `hidden`, `shown` or `reset`, and the pane under that name |
| `telemetry_enabled` | detailed usage was switched on. `source`: `banner` (the bar along the bottom) or `settings` |
| `app_upgraded` | the versions `from` and `to`, and `method`: `in_the_app` or `by_hand` |
| `update_failed` | the versions, the `stage` (`download`, `verify` or `install`) and the `reason`: `folder`, `network`, `withdrawn`, `not_https`, `no_exe`, `no_checksum`, `size`, `not_exe`, `checksum`, `version` or `rename` |

Reasons a machine could not be reached: `name_not_found`, `timed_out`, `refused`,
`unreachable`, `key_not_accepted`, `host_key_changed`, `dropped`,
`no_ssh_on_this_pc`, `not_trusted`, `access_denied`, `sign_in_unreadable`,
`cannot_connect`, `no_powershell`, `copy_failed`, `agent_did_not_start`, `other`,
and `not_tried`. Farsight picks one by looking at the message from ssh or WinRM.
The message itself, which names the machine, stays on your PC.

### Settings

| `setting` | Values |
| --- | --- |
| `time_window` | `30_s`, `1_min`, `5_min` |
| `sample_rate` | `2_hz`, `5_hz`, `10_hz`, `20_hz` |
| `hdr` | `off`, `subtle`, `vivid`, `max` |
| `processors` | `graphs`, `heat_map` |
| `health_chips` | `off`, `warnings`, `notes_too` |
| `frame_time` | `hidden`, `shown` |
| `connect_using` | `automatic`, `ssh`, `winrm` |
| `update_check` | `off`, `on` |

### The demo

Of all this, a demo run adds only the longer `app_started` and one
`usage_summary`: nothing about what was done to the invented machines.

## Time

- **running:** Farsight was running and the PC was awake.
- **visible:** at least part of the window could be seen: not minimised or behind
  other windows, the PC unlocked and its screen on.
- **front:** Farsight was the program being worked in.
- **active:** the mouse or the keyboard was used in its window within the last 15
  seconds. For a view, the mouse was last over that one.
- **other_pc:** visible, and showing a machine other than this PC.

Times are kept in memory and written to `telemetry.ini` every five minutes, as
numbers, so that a run that is cut short is not lost.

## Limits

One install sends at most 150 events a day, and at most 12 a day of each kind
that is sent as it happens. An event more than a day old is not sent. Switching
detailed usage off discards what has been counted and not yet sent.

## What each one is for

| Question | Event | Look at |
| --- | --- | --- |
| What do people come to Farsight to do? | `usage_summary` | `used_for`, with `pattern` for how |
| Does it work when they do? | `process_ended`, `standby_cleared` | `result` |
| Which views earn their place? | `view_used` | `view` by number of events, or by `minutes_active` |
| Where do people get stuck? | `view_used`, `feature_used` | `dead_clicks` and `blocked`; the `tried_...` features |
| Can a new person get a second PC connected? | `add_machine`, `first_connection`, `first_connection_failed` | `result`, `minutes`, `ssh` and `winrm` |
| Is it for this PC or for others, and for how many? | `usage_summary` | `watched`, `other_pcs` |
| Which defaults are wrong? | `setting_changed`, `layout_changed` | `setting` and the values, `hidden` |
| Do people keep using it? | `app_active`, `usage_summary` | `days_since_install`, `install_age`, `days_used` |
