# CodeHarbor — Product and Technical Specification

**Status:** Draft  
**Version:** 0.3  
**Working title:** CodeHarbor  
**Primary platform:** Cross-platform desktop via Qt  
**Architecture:** Remote-first client/server development workspace

---

## 1. Product Summary

CodeHarbor is a cross-platform desktop application for managing multiple persistent remote development workspaces from a single interface.

Each workspace, called a **Dev Session**, normally corresponds to one repository or project, but may instead represent a specific task within a project. A Dev Session contains:

- one or more web or file viewer panes;
- one or more persistent remote terminal panes;
- a fixed workspace layout;
- a remote repository root;
- optional agent-status integration;
- persistent session metadata and UI state.

The desktop application uses a fixed three-region layout:

1. **Sessions sidebar**
2. **Viewer region**
3. **Terminal region**

All development files, commands, processes, repositories, terminals, tmux sessions, and authoritative session state live on a configured SSH server. The client machine provides only the user interface, rendering, input handling, and transport.

**Presentation scope.** Unless a section explicitly says otherwise, the three-region
layout, xterm.js, Monaco, WebEngine profiles and desktop shortcuts below describe
the desktop client. The Android/iOS client shares the same remote service and C++
backend, but presents one selected viewer or terminal at a time from the saved
layout trees. It uses native Qt Quick viewers/editor and an in-process terminal
emulator (`src/mobile`, `src/vt`), not WebEngine. The server-side identity,
persistence, file and security contracts apply to both clients. Mobile build,
capability and navigation constraints are documented in
[`DEVELOPMENT.md`](DEVELOPMENT.md#mobile-clients-android--ios).

---

## 2. Core Design Principles

### 2.1 Remote-first

CodeHarbor must behave as a remote workspace client rather than a local IDE with SSH support added.

The following are always server-side:

- repositories;
- project files;
- working directories;
- shell processes;
- coding agents;
- build and test processes;
- tmux sessions;
- file watching;
- file editing and saving;
- Dev Session definitions;
- pane layouts;
- session metadata;
- unsaved-edit recovery data.

The client must not use the local filesystem for project work.

### 2.2 Persistent sessions

Terminal processes must remain alive when:

- the user switches Dev Sessions;
- a terminal pane is hidden;
- the application disconnects;
- the client application closes;
- the client machine restarts.

Persistence is provided by tmux on the remote SSH server.

### 2.3 Fixed outer layout

The desktop application always contains the same three outer regions:

```text
┌────────────────┬──────────────────────────────┬──────────────────────────┐
│ Sessions       │ Viewers                      │ Terminals                │
│                │                              │                          │
│ Group A        │ ┌──────────────────────────┐ │ ┌──────────────────────┐ │
│   Project 1    │ │ Viewer pane              │ │ │ Terminal pane        │ │
│   Project 2    │ └──────────────────────────┘ │ └──────────────────────┘ │
│                │ ┌──────────────────────────┐ │ ┌──────────────────────┐ │
│ Group B        │ │ Viewer pane              │ │ │ Terminal pane        │ │
│   Task 1       │ └──────────────────────────┘ │ └──────────────────────┘ │
└────────────────┴──────────────────────────────┴──────────────────────────┘
```

Viewer panes never move into the terminal region, and terminal panes never move into the viewer region.

### 2.4 Server-side file semantics

Within CodeHarbor:

```text
file:///home/user/project/README.md
```

always refers to a file on the configured SSH server.

It must never refer to a file on the client machine.

### 2.5 Lightweight extensibility

The initial application does not require a general plugin platform.

The viewer system should instead use a lightweight handler registry so different URL schemes, MIME types, and file extensions can be rendered differently.

---

## 3. Core Concepts

### 3.1 Group

A **Group** is a collapsible container in the sessions sidebar.

Examples:

- Work
- Personal
- Tasks
- Experiments
- Archived

Supported operations:

- create;
- rename;
- delete;
- reorder;
- collapse or expand;
- move sessions into or out of the group.

Rename is available from the group header's context menu or with F2 while the
group is selected in the sidebar.

### 3.2 Dev Session

A **Dev Session** is a saved remote development workspace.

A Dev Session normally represents:

- one repository or project; or
- one specific task within a repository.

A Dev Session contains:

- name;
- group;
- remote repository root;
- default working directory;
- optional task description;
- viewer panes;
- terminal panes;
- viewer-region split layout;
- terminal-region split layout;
- selected pane state;
- lifecycle and connection state;
- agent-status metadata.

There is no separate Project or Task entity in the initial model. Both use the Dev Session abstraction.

### 3.3 Viewer Pane

A **Viewer Pane** is a web browser addressed by a URL. It has an address bar, navigation, and a security context,
and it displays one URL or remote resource at a time.

Everything else it can do — editing a source file, rendering Markdown, showing an image, a PDF, or a directory — is
a *handler* the browser delegates to once a URL has resolved (§7.5). A viewer pane is therefore a browser that can
also edit, not an editor that can also browse. The distinction is normative: it fixes what an unrecognised resource
does (it stays with the browser), and it means no capability may assume it owns the pane.

Viewer panes may contain:

- arbitrary HTTP or HTTPS websites;
- remote source files;
- remote text files;
- Markdown documents;
- JSON, YAML, or TOML;
- images;
- PDFs;
- directories;
- custom internal viewer pages.

Viewer panes are individually splittable within the fixed viewer region.

Because a viewer pane is a browser, it carries the four controls a browser has: **Back**, **Forward**,
**Reload** and **Home**, beside the address field. Each pane keeps its OWN history of what it has shown;
splitting produces a pane with an empty one. Navigating somewhere new truncates whatever was ahead, exactly as
a browser does, and Back/Forward are disabled at the ends of the history rather than silently doing nothing.
Reload refreshes the currently shown handler, not only web pages. A handler without
its own reload primitive is recreated; an editor's RAM-preserving page reload
instead retains its buffer, revision and dirty/pending-save state (§8.1), rather
than rereading the remote file. Home goes to the active Dev Session's repository
root and is disabled when there is no active session. There is no separate "open
this address" button — the address field navigates on Enter.

History is per pane and in memory. It is deliberately NOT persisted to the workspace: where a pane has BEEN is
not workspace state, and a second client has no use for it.

An empty viewer region may show a placeholder without a persisted pane identity.
Entering an address or using its "Open as" action materializes a real viewer leaf
with a nonempty persisted pane id before saving its target, so the file reopens
after a session switch or relaunch rather than existing only in the placeholder.
Agent `open` (including `newPane`) and `split` can also materialize that empty
region and return the real minted pane id. The placeholder itself is never an
addressable pane in the agent inventory.

### 3.4 Terminal Pane

A **Terminal Pane** is an xterm.js-based terminal connected over SSH to a remote PTY attached to a tmux session.

Each terminal pane has:

- stable ID;
- display name;
- Dev Session ID;
- remote working directory;
- tmux target;
- optional startup command;
- harness type;
- connection state;
- attention state.

The display name is the user's to change: a pane can be renamed from its header, and the name is stored with the
split layout, so it survives a restart and is seen by a second client. It is a LABEL and nothing more. A terminal's
identity is its server-minted `terminal_panes` row (§5.2), never its name and never its slot label, so renaming a
pane cannot re-point it at another shell. An empty or whitespace-only name means "no custom name" and the pane
falls back to its generated slot label; names are trimmed and length-capped on the way in.

### 3.5 Remote Server

The client stores as many server profiles as the user wants and connects to ONE at a time. The connect surface
lists the saved servers, marks the one in use, and switching to another tears the current session down before
dialling the new one.

The server may host many repositories, Dev Sessions, tmux sessions, terminal processes, the CodeHarbor workspace
database, the remote helper service, and agent-status adapters.

Every domain row carries a `server_id`, and the client keys its whole workspace by the id the SERVER mints for
itself (§11.1). That is what makes switching safe: rows, layouts, terminal identities and the remembered "last
open Dev Session" all belong to one server, and a reply that arrives after a switch is discarded rather than
painted over the new server's sidebar. Mixing two servers' rows would be a data-integrity fault, not a cosmetic
one.

---

## 4. User Interface

### 4.1 Main Window

The main window consists of a horizontal split containing:

1. Sessions sidebar
2. Viewer region
3. Terminal region

The widths of all three regions are adjustable and persisted.

Each outer region may be collapsible, but the underlying three-region structure remains fixed.

### 4.2 Sessions Sidebar

Each Dev Session row should display:

- session name;
- optional repository or branch subtitle;
- aggregate terminal connection state;
- number of active terminals — **not yet implemented**;
- number of terminals requiring attention — **not yet implemented**;
- unsaved-file indicator — **not yet implemented** (see section 8.2);
- error indicator (delivered as the `Error` value of the aggregate state above,
  not as a separate badge).

> **Implementation status.** The shipped row renders the session name, the optional
> subtitle, ONE aggregate status dot, and a pin toggle. The sidebar data model
> (`SessionsModel::Roles` in `src/models/SessionsModel.h`) exposes `NameRole`,
> `SubtitleRole`, `RowStateRole`, `IsGroupRole`, `CollapsedRole`, `IdRole`,
> `GroupIdRole`, `PinnedRole` and `ArchivedRole`; there is no role for either terminal counter and
> none for unsaved files, so the QML delegate could not draw them even if it tried.
> Tracked in `docs/PLAN.md`.

Suggested state precedence:

1. Error
2. Waiting for input
3. Running
4. Finished with unseen output
5. Idle
6. Disconnected

`Disconnected` means a session that HAD a live terminal and lost it. A session whose panes have never been
opened, and a session with no panes at all, are `Idle`: absence of information is not a disconnection, and
reporting it as one made every row in a fresh workspace read as broken.

**Pinning.** Each row carries a pin toggle, and the sidebar toolbar carries a pin filter beside "add group".
With the filter on, the sidebar shows only pinned sessions and only the groups that contain one; with nothing
pinned it says so explicitly rather than showing the same blank panel a failed load would. Which sessions are
pinned is workspace state, stored on the server so a second client sees the same pins. Whether the FILTER is on
is client-local presentation state (§11.2) — one machine hiding rows must not hide them everywhere.

Sidebar operations:

- create session;
- rename session;
- duplicate session;
- delete session;
- archive session;
- move session between groups;
- reorder sessions;
- mark activity as seen.

Two operations in earlier drafts of this list are NOT implemented and no client
path offers them: "open repository shell" and "reconnect all terminals". A
repository shell is reached by creating a terminal pane in the Dev Session, and
terminals reconnect individually.

Duplicating a Dev Session should copy viewer definitions, terminal definitions, split layouts, repository root, and task metadata, while generating new tmux targets.

**Archiving and deleting are different, and the difference must be obvious in the
interface.** Archiving is reversible and destroys nothing: the session keeps its
panes, layouts and terminal identities, and simply leaves the sidebar's default
view. The archived bit lives on the SERVER, so a session archived on one machine
is archived everywhere; whether archived rows are currently SHOWN is client-local
presentation state (§11.2), because one machine choosing to hide rows must not
hide them for anybody else. An archived row that is shown is marked as archived,
distinguishably from the pin marker.

Deleting is permanent. Deleting a Dev Session destroys its panes and layouts with
it; deleting a GROUP destroys every session inside it, because the server removes
the group's sessions and their panes and layouts in one transaction. Both also
kill the remote tmux sessions of the terminal panes they destroy (§4.4), and the
confirmation says so: the destroyed row is the only record of a pane's tmux
target, so a session left running after it could never be reached again. Both are
therefore confirmed before anything happens, and the confirmation NAMES its
subject — a group's confirmation states how many sessions will be destroyed with
it, counted from the authoritative workspace rather than from the filtered
sidebar, so hidden rows are included in the number. A deletion the server refuses
leaves the row where it is, kills nothing, and reports the failure; the row must
never disappear optimistically and reappear on the next refresh. A kill that
fails after a deletion the server accepted is reported by name and changes
nothing about the deletion.

Both filters are presentation only. Neither may narrow what the client believes
the workspace contains: the same tree answers "does the open Dev Session still
exist" and "how much would this deletion destroy", and a filtered answer to either
is a correctness fault, not a cosmetic one.

### 4.3 Viewer Region

The viewer region contains one or more viewer panes arranged using a recursive split tree.

Supported operations currently implemented in the client:

- split horizontally;
- split vertically;
- close pane;
- navigate to another URL;
- reload;
- choose another applicable viewer handler ("Open as");
- hand a directory-listing entry to a local desktop application through an
  `<appName>://` scheme, from the same "Open as" menu. The binary/metadata view
  itself offers a download action only.

Pane duplication and moving within the viewer region are not implemented. Zoom
controls and an in-app developer-tools action are not implemented either.

**Open as.** A file or directory in a directory listing can be opened with a specific handler instead of the
default one, from a context menu or a small affordance on the row (both reachable from the keyboard). The menu
offers ONLY the handlers that claim that target (§7.5), marks which one is the default, and offers the same
choices "in a new pane", which splits the region through the ordinary split path rather than a second one. A
plain click is unchanged and still opens the default handler in place.

**Open with `<appName>://`.** The same menu can hand the target to a local desktop application by scheme, for
plugins this client knows nothing about. The scheme is validated against the URL grammar (a letter followed by
letters, digits, `+`, `-` or `.`) and refused with a visible message otherwise; the path is escaped before it is
handed over. This is the one path that gives a remote-derived path to the LOCAL desktop, so it never guesses and
never runs anything itself.

### 4.4 Terminal Region

The terminal region contains one or more terminal panes arranged using a recursive split tree.

Closing a terminal pane from that pane's own close button kills its tmux session. The two used to be
separate controls and they are now one: the button asks for confirmation, then ends the remote tmux
session and removes the pane.

**Nothing else kills, unless the row that owns the pane is destroyed.** Only a deliberate press of a
terminal pane's own close button ends a remote session for a pane whose row survives. Every other way
a pane can disappear leaves the tmux session running on the server, to be re-attached later: closing
the application window or quitting the client, a dropped SSH connection and every rung of the
reconnect ladder, switching to another Dev Session, a layout being replaced, reloaded or repaired from
the server, closing a region from the sidebar, and a terminal region destroying a pane for any
internal reason. Those paths all end at the pane's destruction handler, which DETACHES. This is the
point of running the shells under tmux at all, and wiring the kill to pane destruction rather than to
the button press would silently destroy every long-running remote session the moment the user closed
the window.

**Deleting the owning row is the one exception.** Deleting a Dev Session — or deleting a group, which
destroys the Dev Sessions inside it — also kills the tmux sessions of the terminal panes those rows
own (§4.2). Every path listed above leaves a row behind: the pane's `terminal_panes` row still records
its server-minted target, so the user can come back and re-attach, and that is exactly what makes not
killing there the right thing. A DELETED row can never name its session again — nothing in the product
can, because the server is the only place a target is ever minted — so the session would run forever,
holding its shell and any agent inside it, killable only by hand over SSH. Not killing there does not
preserve the user's work, it strands it.

The ordering is delete FIRST, then kill, and **the SERVER says what to kill.** The delete collects the
tmux target of every terminal pane it is about to destroy inside the same transaction that destroys
them, and answers with that list; the client kills exactly those. It must not kill from its own last
workspace read: that is a snapshot, and a pane another client created or retargeted since then is
destroyed by the same delete, so killing from the snapshot would miss it and strand precisely the
orphan described above. A delete the server refuses reports no targets and kills nothing. A pane that
was never attached has no target and the server leaves it out. A kill that fails is reported by name
so the user can clean up by hand, but it never rolls back or blocks the deletion, which has already
happened on the server. A client talking to a server too old to report the list kills nothing rather
than guessing: target names are minted by the server and nowhere else (§5.2).

Possible operations:

- **Close pane:** confirm, kill the pane's remote tmux session, then remove the pane from the layout.
- **Detach:** disconnect while preserving the pane definition, leaving the remote session running.
- **Reconnect:** reattach to the same tmux target.

**Pane controls belong to the PANE.** Splitting and closing are offered on each
pane's header so the action names that pane, not a remembered focus guess. The
palette's **Close and Kill Focused Terminal Pane** resolves the focused pane and
uses the same confirmed close-and-kill path; there is no separate standalone kill
command. Closing a terminal destroys its remote tmux session only after that
confirmation. User-facing viewer close also asks before discarding modified,
saving or conflicted editor work; a clean viewer closes directly. The agent
viewer-control close is a deliberately direct operation (§6.8).

### 4.5 Split Trees

The viewer and terminal regions each use an independent recursive split-tree model.

```text
VerticalSplit
├── Pane A
└── HorizontalSplit
    ├── Pane B
    └── Pane C
```

A new pane should default to splitting the currently focused pane vertically. Split ratios must be persisted per Dev Session.

A layout load is a server round trip, so the user can act on a region before its tree arrives, and can switch
Dev Session while one is in flight. Every layout read and every layout write therefore carries the Dev Session
it belongs to plus a monotonic load generation. A write stamped for a session that is no longer current is
discarded silently — replaying it would corrupt the tree the user is now looking at, and it is not an error the
user did anything about. A write stamped for the CURRENT session that arrives before its tree does is queued and
applied when the tree lands. A region whose layout genuinely cannot be loaded still reports that, as before.

Missing layouts are initialized through `workspace.ensureInitialLayout`, not a
client-side sequence of terminal creation and layout replacement. The daemon
creates initial terminal rows and their layout in one transaction, and returns an
already-stored region unchanged if another client initialized it first. An
explicitly stored empty or null tree is still an existing layout, not permission
to reseed it. Clients adopt the returned authoritative tree and identities. This
operation is part of the current required RPC schema 10 (§10.3); the workspace database is schema 6.

**The pane the user was last working in is remembered per Dev Session**, and
restored when that session is opened again, so reopening a session puts the
keyboard back where it was — including inside a terminal, where the user can carry
on typing without clicking first. Because a terminal is a web page and its focus
is the page's own state, restoring focus means driving it into the page, not
merely marking a QML item focused. The remembered pane is client-local (§11.2):
it describes what somebody was doing at this desk. A restore is stamped like any
other layout operation and is dropped if the user has since switched away, it
waits for the region's tree to arrive rather than firing into an empty region, and
it never overrides a pane the user has clicked in the meantime. Today, pane
selection persistence is driven by pane activation (including pointer/header
actions); keyboard-only traversal between viewer and terminal panes is not
implemented (see §15). A remembered pane that no longer exists falls back to
the first viewer pane silently — a closed pane is not an error.

### 4.6 Settings

Preferences live in one surface with a group list on the left and the selected group's controls on the right,
reachable from the command palette. Groups: **Appearance**, **File viewers**, **Server**, **Tmux**.

Appearance owns:

- **Theme** — Dark or Light. The theme is a named palette, not a boolean, so further themes need no new plumbing:
  every colour in the application resolves through one role vocabulary (`Theme.qml`), and switching repaints
  everything, including the three web surfaces — terminal, editor and Markdown renderer — which are handed the
  same role map (§5.1, §7.5, §8.1).
- **Group colour palette** and its size. A group's name is hashed to a stable index into the active palette and
  that colour tints the group's presentation, so groups stay distinguishable without the user choosing colours.
  The hash is stable across runs and machines. `plain` is the default and applies no tint at all — the historical
  look. `tokyonight` starts from five seed colours and the size is a user preference in the range 5–64. Five is
  the seed itself and is used unchanged; for a larger n the generator repeatedly finds the largest gap between
  neighbouring colours in OKLCH space and inserts their midpoint, so it only ever ADDS to the seed and is only
  invoked when n exceeds the seed count.
- **Toolbar button order.** Each toolbar button declares a stable id; the stored order is reconciled against the
  buttons a given build actually has (unknown ids ignored, missing ones appended), so the setting survives a
  build that adds or removes one. Reconciliation is a view, never a write: only the user reordering persists.
- **Terminal text size** and **rendering resolution** (§5.1).

File viewers owns which handler opens which file extension (§7.5). An empty mapping
means "use the built-in defaults", which is the shipped behaviour; the page lists
what the user has customised and lets them add and remove a mapping, offering only
the handlers that can actually display the type in question. The store is a plain
text file a person can edit, so junk in it — an unknown handler word, a malformed
extension, a wrong value type — is rejected or normalised on the way in rather
than trusted.

Server exposes the stored connection profiles and the actions that already exist for them (connect, disconnect,
update the remote service). Tmux currently explains the fixed per-session mouse-reporting behavior; it has no
editable options. No control in this window may be decorative: every one changes something observable.

All of it is client-local (§11.2). A preference is a property of this desktop, not of the workspace.

### 4.7 Log View

A log surface, reachable from the command palette, shows what the client has recorded: its own diagnostics plus
what it collects from the remote side (SSH diagnostics and the daemon's channel output), each labelled by origin,
because a remote-first application is not debuggable from the client's half alone.

It reads a bounded in-memory ring buffer — capped in entries AND in bytes, so a chatty session cannot grow
without limit — that is filled whether or not the view is open, so a message is not lost by having been emitted
too early. Messages continue to reach the terminal as before: the buffer chains to whatever handler was already
installed rather than replacing it. The view offers severity and text filters, follow-tail that stops when the
user scrolls up, copy, and clear. Credentials never enter the buffer.

---

## 5. Terminal Architecture

### 5.1 Recommended Stack

```text
xterm.js
    ↕ Qt WebChannel
C++ TerminalController
    ↕ libssh
Remote PTY
    ↕
tmux
```

Responsibilities:

- **xterm.js:** terminal rendering and terminal emulation;
- **Qt WebChannel:** JavaScript-to-C++ bridge;
- **TerminalController:** input, output, state, buffering, reconnect logic;
- **libssh:** SSH connection, authentication, channel, and PTY transport;
- **tmux:** remote process persistence.

**Rendering.** The terminal draws through xterm.js's WebGL renderer where the platform provides it and falls
back to the DOM renderer where it does not, and the canvas is sized at the DEVICE pixel ratio of the window it
is in. Getting that ratio wrong is what makes a terminal look soft: the grid is then drawn at fewer physical
pixels than the screen has and scaled up. Text size and rendering resolution are both user preferences (§4.6):
the size changes how big the cells are, the resolution changes how many physical pixels each cell is drawn with,
and a resolution of "follow the screen" is the default. Changing either re-fits the grid and tells the remote
PTY its new dimensions, so the shell re-wraps rather than drawing into a size it does not know about.

The resolution preference may only LOWER the ratio below the display's own. There are no physical pixels above
it for the extra detail to occupy, and a canvas larger than its box on screen can be mapped straight to physical
pixels by the compositor, which draws the whole terminal magnified by the ratio — the two preferences must stay
independent, and this is what keeps them so.

The lowered override is distinct from the browser's native ratio. Screen/zoom
changes that resize the page re-read that native value and reapply the retained
preference, rather than treating the old lowered override as the display's new
maximum. Disposing the controller removes its resize listener and restores the
original ratio property.

A WebGL context is capped per renderer process, so opening panes can take one away from a pane that already has
it, and a WebGL renderer that loses its context never paints again while its buffer, its bridge and its remote
shell all stay healthy. A pane that loses its context therefore reloads its page once with WebGL disabled: the
mount handshake replays the controller's retained output, and one window-change request makes the remote shell
repaint the screen.

The page owns the asynchronous WebChannel mount handshake from its start:
`pagehide` retires a pending mount before its callback can create a host or touch
a replacement page's DOM. An established host disconnects its signals and disposes
its renderer on teardown; a late callback does not remount it.

**Clipboard.** The pane's tmux session runs with mouse reporting on, so an ordinary drag inside the grid belongs
to the program in the terminal rather than to the browser. Selecting text is nonetheless the PLAIN left drag
(§5.7): the modifier hands the mouse to the program instead, and a local selection stays until it is replaced.
Nothing is ever put on the clipboard without being asked for: copying is
`Ctrl+Shift+C` (`⌘C` on macOS), the terminal's own menu, or — with something selected, and outside macOS —
plain `Ctrl+C`, which then clears the selection so that the next `Ctrl+C` is the interrupt again (§5.7). All
three put the current selection on the system
clipboard. Pasting the system clipboard is `Ctrl+V` or `Ctrl+Shift+V` (`⌘V` on macOS) or the menu, and sends it to
the shell, guarded by bracketed paste where the application asked for it. (A middle click is a mouse button like
any other and is reported to the remote side, where tmux answers it by pasting its OWN most recent copy — which
is not the system clipboard and is empty until something has been copied inside tmux.) A paste is chunked through the same
flow control as ordinary output and, like it, is never split inside an escape sequence (§5.5). Scrolling and
scrollback behaviour are unchanged by any of this: the wheel is reported to the remote side, so it scrolls
tmux's history. The full division of mouse actions between the remote program and the application is §5.7.

### 5.2 Terminal Creation

When opening a terminal pane:

1. Resolve the configured SSH server.
2. Connect or reuse an existing SSH connection.
3. Verify the host key.
4. Authenticate.
5. Open an SSH channel.
6. Request a remote PTY.
7. Set the terminal type.
8. Attach to or create the terminal pane's tmux target.
9. Connect remote output to xterm.js.
10. Connect xterm.js input to the SSH channel.
11. Forward terminal-size changes to the remote PTY.

Suggested command:

```bash
tmux new-session -A \
  -s 'ch_<dev-session-uuid>_<terminal-uuid>' \
  -c '/remote/working/directory' \
  -e 'OMP_DEV_SESSION_ID=<dev-session-uuid>' \
  -e 'OMP_TERMINAL_ID=<terminal-uuid>' \
  -e 'CODEHARBOR_CONTROL_SOCKET=<window-control-socket>' \
  -e 'CODEHARBOR_AGENT_SOCKET=<accepted-agent-socket>' \
  \; set-option -t '=ch_<dev-session-uuid>_<terminal-uuid>:' mouse on \
  \; set-environment -t '=ch_<dev-session-uuid>_<terminal-uuid>:' \
      OMP_DEV_SESSION_ID '<dev-session-uuid>' \
  \; set-environment -t '=ch_<dev-session-uuid>_<terminal-uuid>:' \
      OMP_TERMINAL_ID '<terminal-uuid>' \
  \; set-environment -t '=ch_<dev-session-uuid>_<terminal-uuid>:' \
      CODEHARBOR_CONTROL_SOCKET '<window-control-socket>' \
  \; set-environment -t '=ch_<dev-session-uuid>_<terminal-uuid>:' \
      CODEHARBOR_AGENT_SOCKET '<accepted-agent-socket>'
```

Stable IDs should be used for tmux names rather than user-facing display names.

Client terminal-row resolution caches and in-flight requests are scoped to the
Dev Session as well as the opaque row identity. Legacy layout labels and row ids
occupy separate namespaces; a cached target from one session cannot attach a
different session that supplies the same row id. Same-context cached reconnect
remains supported.

PANE IDENTITY IN THE ENVIRONMENT. The two `OMP_*` variables are how an agent hook
says which pane it is in: `remote/src/hooks/oh-my-pi-hook.ts` reads exactly these
two names, and an event that arrives without them names no pane and is dropped.
They are passed to the command builder as values, never parsed back out of the
tmux target — the target is a formatted name, not a data source. A nonempty
provenance pair requires both IDs; if either is missing, both IDs and both route
variables are suppressed rather than borrowing another pane's identity.
The required `server.info.agentSocket` supplies the accepted producer endpoint as
`CODEHARBOR_AGENT_SOCKET` for both new-session `-e` and session `set-environment`.
The client does not overwrite user HOME/XDG settings or the global tmux environment.

All four managed variables are passed with `new-session -e` before the first
shell can fork. An unavailable value is explicitly `NAME=`, not an omitted `-e`,
so a stale tmux-master value cannot leak into that initial shell. For later
tmux-created children, the session receives each exact available value or
`set-environment -r NAME` for a missing one. Plain `-u` is not sufficient because
it would reveal a stale master/global fallback. No global environment is changed.

This does NOT retrofit running processes. `new-session -e` applies at creation;
with `-A`, attaching to an existing session ignores those `-e` options. Session
`set-environment` updates only future children spawned by tmux. A new program
forked by an already-running shell still inherits that shell's old environment,
even if the program itself was started after reattachment. A mismatched old shell
therefore needs a new tmux-created shell, window or session; restarting the agent
inside that same old shell is not a repair. Already-running agents are unchanged.

The server owns the target string. Terminal targets supplied through the
workspace RPC are accepted only when they are 1–200 characters from
`[A-Za-z0-9_-]`. In particular, `:` and `.` are rejected rather than rewritten,
because tmux interprets them as session/window/pane separators. The separate tmux
`killSession` operation treats its argument as a literal session name: it looks up
an exact name in a marked session listing, then kills only that entry's tmux-issued
`$id`. It never gives the caller's name to tmux's target parser, whose client/tty
fallback can select another session even with an `=` prefix.

### 5.3 Connection Model

Use one authenticated SSH connection to the configured server, with multiple independent SSH channels.

```text
SSH Connection
├── Terminal Channel A
├── Terminal Channel B
├── Terminal Channel C
├── CodeHarbor RPC Channel
└── Agent Status Channel
```

An ordinary command's channel EOF does not disconnect the shared connection.
When channel I/O discovers that the underlying SSH transport has closed, the pool
reports `Disconnected` rather than retaining a stale `Connected` state. Final
buffered channel bytes remain readable; normal disconnect or reconnect performs
the eventual session/channel cleanup. State observers may reconnect immediately,
and an old channel completion must not alter the replacement connection.

### 5.4 Background Connections

The following must be treated as separate concerns:

1. remote process persistence;
2. SSH channel persistence;
3. xterm.js renderer lifetime.

Recommended behavior:

- tmux session remains alive at all times;
- terminal SSH channel normally remains connected;
- hidden xterm.js renderers may be suspended;
- terminal output continues to be drained and buffered while hidden.

A terminal controller should therefore exist independently from its visible xterm.js view.

### 5.5 Output Buffering

Suggested batching:

- flush every 5–15 ms; or
- flush after 4–16 KiB;
- whichever occurs first.

For hidden terminals:

- retain the most recent 1–4 MiB locally;
- continue draining the SSH channel;
- rely on tmux history for older output;
- do not persist full terminal transcripts by default.

**Escape-sequence boundaries.** A flush is never allowed to cut an ANSI escape
sequence in half: an incomplete trailing sequence is held back and emitted with
the bytes that complete it, and the same rule governs a paste (§5.1) and the
point at which a hidden terminal's rolling buffer is trimmed. A bound on the
held-back tail keeps malformed remote output from growing the pending buffer
without limit.

**Backpressure.** Output is emitted to the renderer against an acknowledged
consumed-byte count: past a fixed window of emitted-but-unacknowledged bytes,
further flushes go into the same rolling buffer the hidden case uses instead of
being handed to the renderer. This is what stops a runaway remote process from
queueing an unbounded amount of data in the JavaScript bridge and the browser
engine. The renderer acknowledges what it has consumed, and buffered output is
released as the window reopens.

### 5.6 Reconnection

Suggested terminal states:

```text
Unloaded
Connecting
Authenticating
OpeningChannel
AttachingTmux
Ready
Disconnected
Reconnecting
Error
```

Suggested retry delays:

```text
1 s, 2 s, 5 s, 10 s, 30 s, then every 60 s
```

Manual reconnect should bypass the wait.

A DROPPED NETWORK MUST COST NOTHING. `tmux new-session -A` attaches to the pane's session when it exists and
creates it when it does not, and it says which it did nowhere. So a reconnect is silent about the one thing that
matters: whether the user's shell — and whatever was running in it — is still there.

What the client owes the user here is a notice when the session it was using is gone, and SILENCE otherwise. The
notice is worth getting right in both directions: staying quiet about destroyed work leaves the user typing into
a shell that has lost their build, and crying wolf tells them their work is gone when it is sitting right there,
which is worse — it is the most alarming thing a terminal can say, and saying it on a guess destroys trust in
every later report.

It is therefore raised ONLY on positive evidence from tmux, never inferred from a failure or from our own clock:

- On every attach the client records tmux's `session_created` for the target, as tmux reported it.
- A later attach reports the session lost only when the value it sees is STRICTLY GREATER than the one recorded.
  tmux never changes a session's creation time, so a later one is necessarily a different session wearing the
  same name.
- Nothing recorded means nothing to report: a brand new pane, a first attach, and a pane whose earlier attach
  opened a channel but never got a session all stay silent, because none of them can have lost anything.
- An unchanged value is the ordinary reconnect, whatever either machine's clock reads. A probe that cannot see
  the session answers nothing and forgets nothing.

The first version compared tmux's timestamp against the CLIENT's wall clock at the moment it issued the attach,
and gated that on "has this pane attached before in this process". Both halves are guesses. Two machines' clocks
need not agree, so a session that was already there could read as newly created and announce destroyed work that
was never destroyed. `tst_liveterminalfactory` holds the corrected contract against a real severed connection:
the session survives, the process running inside it keeps running, and the notice stays silent.

### 5.7 Mouse Behaviour

The pane's tmux session is created with mouse reporting on (§5.2), and that is deliberate: it is what lets the
wheel scroll tmux's history and lets a program that asked for the mouse — vim, htop, and the like — receive it.
An empty-history wheel scroll must not leave the pane in tmux copy mode with a
`0/0` indicator intercepting keyboard input. A session-local `after-copy-mode`
hook cancels `copy-mode -e` when history is empty; deliberate copy mode and
mouse-drag selection remain available. The hook is refreshed on attach and does
not alter server-wide mouse bindings.


Reporting is NOT, however, allowed to take drag-selection away from the user. It used to: a plain drag went to
tmux, tmux started its copy-mode highlight, and tmux's default `MouseDragEnd1Pane` binding
(`copy-selection-and-cancel`) cleared that highlight the instant the button came up — so selecting text with the
mouse visibly did not work, and the documented remedy was a modifier nobody would guess. Selecting text with a
drag is the single most ordinary thing a terminal does, so it is the PLAIN gesture, and the modifier is what
hands the mouse to the program:

| Action | Who handles it | What happens |
|---|---|---|
| Wheel | The remote program | Scrolls the tmux session's history; a program that asked for the mouse gets the wheel itself. Never withheld — it is why reporting is on at all. |
| Left drag | The application | Makes a local selection in xterm.js. It stays until it is replaced or the user types, and nothing is copied automatically. |
| Shift+drag (Option+drag on macOS) | The remote program | Reported as an ordinary drag, which is how a full-screen program's mouse handling is reached. |
| Left click | The application | Places the local selection anchor. A click with the modifier is reported to the program, which is how you hit a button in a full-screen program. |
| Ctrl+click (⌘+click on macOS) on an OSC 8 link | The application | Opens the link in the system browser. Only absolute HTTP(S) URLs without credentials are accepted. The privileged terminal page never navigates or opens a window. |
| Double click, triple click | The application | Selects a word or a line locally. Hold the modifier to report the press to the program instead, so tmux's own word/line selection remains available. |
| Right click | The application | Never reported to the remote side. It opens CodeHarbor's own menu — see below. |
| Middle click | The remote program | Reported like any other button. Inside tmux that pastes tmux's own most recent copy, which is not the system clipboard. |
| `Ctrl+Shift+C` (`⌘C` on macOS) | The application | Copies the local selection to the system clipboard. Consumed even with nothing selected, so a copy key never reaches the program. |
| `Ctrl+C` with a selection (not macOS) | The application | Copies, and clears the selection. See below. |
| `Ctrl+C` with nothing selected | The remote program | The interrupt, unchanged. On macOS `Ctrl+C` is always the interrupt. |
| `Ctrl+V`, `Ctrl+Shift+V` (`⌘V` on macOS) | The application | Pastes the clipboard into the shell (§5.1). See below. |

**How the inversion is implemented.** xterm.js decides between "report this to the program"
and "make a local selection" in a single predicate, `SelectionService.shouldForceSelection()`, which reads the
Shift flag (the Option flag on macOS). It is not configurable, so the flag's SENSE is flipped on the event before
xterm.js sees it, in the capture phase, and only while mouse reporting is actually on — with reporting off,
xterm.js already owns the mouse and Shift keeps its ordinary "extend the selection" meaning. Turning tmux's
`mouse on` off would have been the naive alternative and is wrong: it takes the wheel away from tmux's
scrollback.

BOTH MOUSE ENCODINGS REACH THE PROGRAM. Under SGR (`?1006h`) a report is ordinary text and travels the same way
a keystroke does. Under the DEFAULT X10 encoding it is not text at all: the column and the row are single bytes,
so a click past column 95 carries a byte above `0x7f`, and xterm.js hands such a report to `Terminal.onBinary`
rather than `onData` precisely because it must not be mangled. That path was unhandled and the report was simply
dropped, which made a documented promise — a modifier-drag reaches the program — quietly false for any program
that negotiated X10.

It is forwarded now, and TWO properties are load-bearing:

- BYTES SURVIVE. `sendInput` carries a `QString` the client encodes as UTF-8, which rewrites exactly the bytes
  that made xterm.js choose the binary path: a column byte of `0xAB` would arrive as `0xC2 0xAB`, one click at
  the wrong column plus a stray byte in the program's input. So binary travels base64 through its own slot,
  `ch::TerminalBridge::sendBinaryInput`, decoded with strict validation — a malformed payload is refused rather
  than written to the shell as garbage.
- ORDER SURVIVES. Binary goes through the SAME input queue as text rather than straight to the bridge. A mouse
  report sent past a queue still holding a paste would overtake it, and the program would see the click before
  the text typed ahead of it. For the same reason the two kinds are never coalesced into one call: they go to
  different slots, and one call can only be one of them.

In practice every pane is a tmux session (§5.2) and tmux negotiates SGR with its own outer terminal, so X10 is
the rarer path — which is exactly why it went unnoticed, and why `tst_terminalpage` now drives a drag with ONLY
`?1000h` enabled and asserts the encoded bytes arrive.

**Why the right button is the exception.** tmux's default right-button binding draws a menu inside the terminal
grid, and that menu closes again on the next mouse report — so simply moving the pointer dismissed it before it
could be used. Making the right button usable therefore means not reporting it at all: a right press is
swallowed in the browser's capture phase, before xterm.js can turn it into a mouse report, and CodeHarbor opens
its own menu instead. This is the only button the application withholds from the remote side.

The menu offers **Copy**, **Paste** and **Select All**. Copy is greyed out when there is no selection, because
with nothing selected there is nothing to copy. The menu also names the modifier for local selection, so the
Shift (Option) rule is discoverable from the terminal rather than only from this document. It closes when an
item is chosen, on Escape, and on a mouse press outside it — and, unlike tmux's, never on pointer movement.
Nothing here copies anything the user did not ask for: there is no copy-on-select and no copy-on-release.

**`Ctrl+C`.** With text selected, `Ctrl+C` copies rather than interrupting, as Windows Terminal does: the user
has just selected something, so there is nothing they could have meant to interrupt. Copying then CLEARS the
selection, and that is what makes the rule safe — the very next `Ctrl+C` is the interrupt again, so a selection
left behind by accident can cost one keypress and never more. macOS is excluded: copy has a key of its own
there (`⌘C`), so `Ctrl+C` has nothing to disambiguate and stays the interrupt in every state.

**`Ctrl+V`.** Paste is the plain chord, matching `Ctrl+C` above and every other desktop application; the older
`Ctrl+Shift+V` keeps working. The cost is named rather than hidden: `Ctrl+V` no longer reaches the program as
`0x16`, which is readline's `quoted-insert` and vi's literal-next. That byte is what xterm.js would otherwise
produce, so the key is released to the browser instead — the handler declines it WITHOUT calling
`preventDefault()`, which is the whole mechanism, because it leaves the native paste command intact and lets
xterm.js's own clipboard handler add the bracketed-paste markers (§5.1). Intercepting the key and reading the
clipboard directly would lose both the bracketing and X11 middle-click paste. macOS is excluded: `⌘V` is already
the paste key there, so plain `Ctrl+V` remains the control byte.

---

## 6. Agent Awareness

### 6.1 Purpose

CodeHarbor should show whether a coding agent is starting, running, waiting for input, idle, finished with unseen output, stopped, errored, or disconnected.

Terminal-screen scraping should not be the primary mechanism.

### 6.2 Supported Harnesses

Initial harness metadata:

```text
generic
oh-my-pi
pi
claude-code
```

Oh My Pi is the highest-priority integration.

INSTALLING THE OH MY PI PRODUCER. Oh My Pi's extensibility surface loads a
MODULE that default-exports a factory and registers handlers on the runtime
event bus; it never runs a shell command for a lifecycle event. The producer is
therefore `remote/src/hooks/oh-my-pi-extension.ts`, and it is installed ONCE per
machine rather than per pane or per session, by placing it where the harness
auto-discovers extension modules:

```bash
mkdir -p ~/.omp/agent/extensions
ln -s /path/to/codeharbor/remote/src/hooks/oh-my-pi-extension.ts \
      ~/.omp/agent/extensions/codeharbor.ts
```

Roots verified by observation against `omp/17.3.4`, by loading a probe module
and running a real agent with no flags: `~/.omp/agent/extensions/` loads,
`~/.omp/agent/hooks/pre/` loads, and `~/.omp/hooks/pre/` does NOT — the user
root is the agent directory, not `~/.omp` itself. `<cwd>/.omp/extensions/` scopes
it to one project, and `omp --hook=<path>` (an alias for `--extension`) loads it
for a single run, which is a way to try it rather than a way to install it.
A symlink is preferred over a copy so the producer cannot silently go stale
against the wire contract it shares with the bridge.

This is written down because getting it wrong shipped a dead integration. The
first producer was a CLI script (`remote/src/hooks/oh-my-pi-hook.ts`) whose
header documented installing it as `session_start -> node oh-my-pi-hook.ts
session_start` in a harness "hook config". No such configuration exists, so
nothing ever invoked the script and no event ever reached the bridge — a pane
running an agent read "running" in the sidebar indefinitely, including long
after the agent had finished, because the chain had no producer at its head.
The mapping (§6.5) and the monitor were correct throughout. The CLI script
remains for harnesses that genuinely do shell out per event, and for the test
fixtures that drive it.

A producer must be silent when the pane coordinates (§5.2) are absent: that is
an agent running outside CodeHarbor, which is the common case, and it must cost
nothing and print nothing. It must also never block or outlive a firing —
SPEC 6.4 — and specifically must never throw out of a `tool_call` handler,
which the harness treats as "block this tool call".

### 6.3 Remote Agent Bridge

A shared remote relay receives harness events over one per-user Unix socket.
Each connected CodeHarbor window runs its own `codeharbor-bridge` stdout proxy;
the proxy subscribes to that relay and SSH forwards its JSONL stream to the
window's AgentStatusMonitor.

```text
Oh My Pi extension ───────┐
Pi extension ─────────────┼── Unix socket ── shared event relay
Claude Code hooks ────────┘                       ├── bridge proxy ── SSH ── window A
                                                 └── bridge proxy ── SSH ── window B
```

The first proxy starts the relay if necessary; concurrent starts elect one socket
owner. The relay is independent of that first window's SSH channel. Closing or
losing one proxy does not close another reader, its producer connections, or the
shared socket. After its last reader leaves, the relay shuts down after a bounded
idle timeout; producer traffic alone does not keep a readerless relay alive.
Stale relay ownership locks are removed only if their device/inode still match
the ownership record that was inspected; a concurrent starter's replacement lock
must not be unlinked.

Every reader receives subsequent validated events and applies its existing
workspace filtering. There is no event history or replay guarantee. Reader queues
are bounded, and a slow or failed reader is retired independently rather than
blocking all windows. The event schema is unchanged; opening another window does
not require restarting an already-correctly-routed producer or changing its
environment.

Reader subscription uses a separate versioned handshake and acknowledgement,
not a producer event. A still-running older single-output bridge cannot serve
new subscribers: connection fails with an explicit upgrade/restart diagnostic
rather than claiming healthy delivery. Upgrade or restart that older owning
connection; never remove its live socket or terminate an unrelated process to
make another window connect.

Suggested socket:

```text
$XDG_RUNTIME_DIR/codeharbor.sock
```

Fallback:

```text
~/.cache/codeharbor/events.sock
```

The required `server.info.agentSocket` reports the actual shared relay endpoint,
using the same production resolver as the bridge. A current accepted server must
supply a nonempty absolute pathname without NUL; missing or invalid metadata is
incompatible. No endpoint is guessed from a control socket, recovery directory or
profile. Accepted endpoint metadata is cleared on retirement before readiness can
reopen, and TerminalFactory propagates it as `CODEHARBOR_AGENT_SOCKET`.

Resolution first honors a valid explicit `CODEHARBOR_AGENT_SOCKET`; only when it
is absent do the XDG/HOME defaults above apply. A present invalid override fails
without falling back to another socket. This is a shared producer route, not the
per-window viewer-control socket (§6.8), and needs no new event-schema version.
The running-shell inheritance limits in §5.2 still apply.

### 6.4 Internal Event Schema

```json
{
  "version": 1,
  "timestamp": "2026-07-20T01:20:30.123Z",
  "harness": "oh-my-pi",
  "devSessionId": "session-uuid",
  "terminalId": "terminal-uuid",
  "state": "waiting_input",
  "event": "ask_started",
  "summary": "Agent is waiting for structured input",
  "metadata": {
    "tool": "ask"
  }
}
```

The timestamp is strict: it must be a valid ISO 8601 date-time with exactly
three fractional-second digits and either `Z` or a numeric timezone offset.
Invalid calendar dates, missing milliseconds, and other timestamp shapes are
dropped by the bridge.

`metadata` is free-form, but the tool name is keyed **`tool`**. That is not a
preference: all three shipped adapters in `remote/src/adapters/` emit it under
that exact key — the shared `pi-family.ts` mapping handles the Pi and Oh My Pi
adapters' `tool` field, and `claude-code.ts` renames the harness's `tool_name`
to it. An adapter that picks a different key compiles, validates and relays
fine, and the client simply never sees a tool name.

Bridge output is bounded to a 1 MiB JSON payload (excluding its newline) and
1024 nested containers, counting the event envelope, to match the Qt consumer's
JSON parser. If optional decoration exceeds either bound, the relay removes
`metadata` first, then `summary`, preserving the core state event where possible.
An unencodable event or one still over the bounds without optional fields is
dropped rather than sent as an unreadable frame. This is an agent-bridge output
compatibility limit, not a new nesting limit on workspace, RPC or viewer control.

Supported states:

```text
starting
running
waiting_input
idle_unseen
idle
error
stopped
unknown
```

Harness adapters must never block or break the coding agent if CodeHarbor is unavailable.

### 6.5 Oh My Pi Adapter

Suggested initial mapping:

```text
session_start            → starting
agent_start              → running
tool_call: ask           → waiting_input
tool_result: ask         → running
agent_end / settled      → idle_unseen  (running, when willContinue is set)
session_shutdown         → stopped
agent or hook error      → error
```

PRECEDENCE. The error flag is not part of the event vocabulary — it is a separate marker
the harness may set on any firing — so the mapping needs an order, and it is:

1. A **shutdown** event (`session_shutdown`; `SessionEnd` for Claude Code) always maps to
   `stopped`, whether or not the error flag is set. The session is over and observed to be
   over, nothing further can ever arrive for that terminal, and `stopped` is therefore the
   terminal's last word. A flag that could mask it would leave the sidebar row permanently
   in `error` for a session that no longer exists — reachable by the ordinary mistake of a
   producer that sets the flag once and never unsets it.
2. Otherwise the **error flag** outranks the native event name: an `agent_end` that blew up
   is an `error`, not a completion.
3. Otherwise the table above applies.

A COMPLETION MUST ACTUALLY BE ONE. Oh My Pi's `agent_end` carries `willContinue`, and it
is set when the agent is about to keep going — a turn that ended only so the next one can
start. Mapping that to `idle_unseen` would announce "Agent finished", arm the Dev Session's
unseen-completion badge and raise a desktop notification in the middle of work the user is
still waiting on, then do it again at the next boundary. So `agent_end` with `willContinue`
set maps to `running`, which is what the agent is doing, and only a final `agent_end` is a
completion. Claude Code's `SubagentStop` does not change the main terminal's status:
it describes a child agent, not whether the main agent is working or finished.

The same order holds for every adapter, not just Oh My Pi. Pi shares Oh My Pi's mapping
outright (`remote/src/adapters/pi-family.ts`, used by both) and Claude Code implements the
same rule over its own hook names.

### 6.6 Fallback Activity Detection

Without a harness adapter, CodeHarbor may expose only coarse states. Those states are
drawn from the SAME `state` vocabulary as section 6.4 — a fallback must never invent a
value the desktop client cannot interpret — and only this subset is used:

```text
starting     no terminal output observed yet
running      output observed within the idle threshold
idle         no output for longer than the idle threshold
```

The derivation lives on the CLIENT, in `ch::AgentStatusMonitor`
(`src/agent/AgentStatusMonitor.{h,cpp}`), not in the daemon. The daemon has no per-pane
source of terminal output: an adapter never sees a byte of it, and giving the daemon one
would mean either a per-pane server-side tmux tap or a client-to-daemon stream duplicating
every terminal byte back over SSH. The client already has the bytes —
`ch::TerminalController` ingests them for the renderer — so `ch::TerminalFactory`, the one
object that knows both a pane's `terminal_panes` row id and the PTY channel its bytes
arrive on, reports the FACT of output (never its content) to the monitor, which derives
the three states above. The full vocabulary is `AGENT_STATES` in `remote/src/events.ts`.

DETACHED PANES. The bytes only exist while the pane is attached, and a pane is
detached the moment the user switches Dev Session: the client destroys the other
session's panes and closes their PTY channels. So the one input this derivation
has disappears for exactly the sessions the sidebar dot exists to report on. What
that used to produce was not a gap but a LIE — the quiet window elapsed a couple
of seconds after the switch and the row settled on `idle`, i.e. "finished",
about a session that might be running a half-hour build, and it stayed there
because the silence timeout below deliberately skips a pane the client believes
it is watching.

Two rules fix it, and neither streams a byte:

- `ch::AgentStatusMonitor::noteTerminalDetached` is reported by
  `ch::TerminalFactory::detach`. It withdraws the client's claim to be watching:
  a state that was DERIVED from the activity clock becomes `unknown`, because
  that is what the client now knows. States the clock cannot express are
  untouched, on the same rule as everywhere else in this section — an unseen
  completion, `waiting_input`, `error` and `stopped` all survive a detach,
  since they are facts somebody reported rather than inferences from output.
- tmux itself already records when each session last printed, and keeps doing so
  with no client attached. `tmux.paneActivity` (§ 10.2, "tmux discovery") reports
  that per pane, and the client polls it while it has panes it cannot see, feeding
  `noteRemoteActivity`. This is NOT the per-pane tmux tap rejected above: it
  carries one TIMESTAMP per pane, never output, and it is a poll the client
  already has an RPC channel for rather than a new stream.

The poll answers in whole seconds and runs every few seconds, so the quiet window
it drives (`kRemoteIdleThresholdMs`) is deliberately wider than the local one: at
the local two seconds a pane would flap between `running` and `idle` from
sampling alone. A pane tmux cannot date — `lastActivityMs` is null, which is also
what an unknown tmux format string produces — reports NOTHING rather than an age,
because absence of evidence must never be relayed as evidence of silence.

Only a pane whose `terminal_panes.harness` column is literally `generic` takes its state
this way. A pane with no harness configured is a plain shell, and treating a shell's
output as agent activity would light up every terminal in the sidebar; a pane with an
adapter harness gets its state from the wire, which is strictly better information.

A pane the client mints is created WITH `harness = "generic"`
(`ch::SessionLayouts::mintTerminalPaneRow`), so this detection is on by default for
terminals opened from the UI. It has to be set at creation by somebody: for a long time
nothing wrote the column at all, which left every pane NULL, meant the clock never ran for
anyone, and made the sidebar row permanently read "Idle" — the visible bug that is the
reason this paragraph exists. The column remains the switch, not the default: a user can
change a pane's harness from the pane itself (naming its adapter, or "plain shell" to opt
out of the clock entirely), and a pane stored before this was fixed keeps its NULL,
and stays off the clock, until somebody sets one.

AUTODETECTION. A live agent event names the harness it came from, which is better
information than the column: an event can only come from an adapter that exists.
When one names a harness for a pane whose stored harness is exactly `generic`, the
client writes the observed name to the column, through the same
`workspace.updateTerminalPane` mutation the pane's own harness control uses, and
only on a real change — an agent repeats its harness on every event and this must
not become a write per event.

An observation can arrive before the client has any workspace tree to judge it
against: the agent bridge relays as soon as its socket is up, which on a cold
start is before `workspace.list` has answered. Because an observation is reported
only when the observed harness CHANGES, discarding that first one would lose the
detection for the whole session — the steady stream of same-harness events that
follows never mentions it again. Such an observation is held and settled against
the next authoritative tree, which either lists the pane (judge it by the rule
above) or proves it gone by listing its Dev Session without it (discard it). The
state the agent reported survives that wait: a pane row that exists only because
an event created it has never been registered from the tree, so registering it —
as `generic` first, and as the observed adapter once the write lands — must not
discard what the wire already said about it.

Newly minted or rediscovered terminal rows must reach the creating client's
sidebar/agent registrations without a reconnect. After a current-session ordinary
mint, atomic initial-layout winner, or legacy-row discovery succeeds,
`SessionLayouts::terminalRowsChanged` triggers an authoritative workspace-metadata
reread. The controller does not invent a local row: registration reconciles early
and late adapter observations against the server's row and harness metadata.
This refresh does not reload the layout, advance pane ownership/reset generation,
or replace live panes just to update their sidebar state.

`generic` is the ONLY value an observation may overwrite. A NULL or empty harness
is the user's "plain shell" — they have said this pane is not an agent, so
nothing may relabel it on their behalf. That governs where the pane's state may
be DERIVED from, not what may be reported about it: output is never read as
activity for such a pane, and this write never happens, but a real agent event
naming the pane is a fact rather than a guess and is displayed like any other.
An explicit adapter is the user's answer to this same question and outranks an
observation. A user who deliberately chose "Generic agent" is indistinguishable
from the mint default and will be upgraded — accepted deliberately, rather than
recording which of two identical values was meant in the schema.

Loss of the SSH channel is a TRANSPORT condition, reported by the client's own connection
state, so there is deliberately no `disconnected` agent state here.

It must not pretend to reliably distinguish agent work, long-running commands, waiting for input, or completion.

### 6.7 Silence Timeout

A harness that is killed — or whose host reboots — emits no shutdown event, so the last
state it reported would otherwise be kept for the lifetime of the client. After
`ch::AgentStatusMonitor::kStaleTimeoutMs` (15 minutes) of silence on BOTH channels — no
agent event and no terminal output — a pane is demoted to `unknown`.

Three rules make that safe:

- Only `starting` and `running` age. They are the states that assert a live agent is doing
  something right now. `waiting_input` and `idle_unseen` are the user's to-do list and stay
  true until somebody acts on them; `idle`, `stopped`, `error` and `unknown` assert no
  liveness to withdraw.
- The target is `unknown`, never `idle`. The client does not know whether a silent agent
  died or is thinking, and `unknown` is the vocabulary's word for exactly that.
- Terminal output refutes the silence for EVERY harness, not just `generic`. An agent that
  is working almost always prints, so the window only elapses for a pane that has said
  nothing at all on either channel.

### 6.8 Agent Viewer Control

Agent integration is otherwise observational (6.1). This is the one place it is not: an
agent running in a terminal pane may DRIVE the viewer region, so it can put a file, a diff,
a directory or a page in front of the user instead of pasting it into the terminal.

The path exists because the two ends are on different machines. The agent is a remote
process; the viewer panes are QML objects in the desktop client. It reuses the RPC channel
the client already owns rather than adding a transport:

```text
agent tool (codeharbor-mcp / codeharbor-view)
  -> the Unix socket named by $CODEHARBOR_CONTROL_SOCKET in the pane, which is
     $XDG_RUNTIME_DIR/codeharbor-control-<token>.sock (or, with no runtime
     directory, ~/.cache/codeharbor/codeharbor-control-<token>.sock), bound by
     THIS window's codeharbord with socket permissions enforced as 0600
  -> `viewer.command` id-less JSON-RPC notification on the RPC channel
  -> ch::ViewerCommandService -> Main.qml -> ViewerRegion / SessionLayouts
  -> `viewer.commandResult` request back to codeharbord
  -> the answer on the agent's still-open socket connection
```

New socket directories are requested with mode 0700, but an existing runtime or
cache directory is not made private by recursive directory creation. The listener
therefore refuses startup if it cannot enforce 0600 on the socket itself.
The daemon can continue serving file and terminal operations without viewer control.

The bridge channel (6.3) is deliberately NOT used: it is a one-way status relay whose stdin
is a lifetime watchdog, so nothing can travel client -> server on it, and a pane command
that cannot be answered is worse than none.

Operations, all addressed by viewer pane id (`list` reports them; omitting the id targets
the focused pane):

```text
list    -> { focusedPaneId, panes: [ { paneId, url, title } ] }
open    { url, pane?, newPane?, kind? }        -> { paneId, url }
split   { orientation: horizontal|vertical, pane? } -> { paneId }
close   { pane? }                              -> { paneId }
focus   { pane? }                              -> { paneId }
reload  { pane? }                              -> { paneId }
```

The agent `close` operation removes the pane directly, without the user-facing
unsaved-editor confirmation. Agent skills must ask before closing a pane that may
hold the user's unsaved work; using the same layout mutation does not imply the
same confirmation step.

`url` accepts an `http(s)://` address, a `file://` URL naming a file on the SERVER (2.4), or
a remote path — relative paths resolve against the Dev Session's repository root (7.1), and
a trailing slash asks for the directory listing. `codeharbor-internal://` is refused: it is
an implementation detail of the privileged handlers (7.4). `kind` is the "Open as"
vocabulary (4.3); omitted, the handler registry chooses.

Refusals are named so an agent can act on them: `bad_request`, `busy`, `timeout`,
`not_active_session`, `unknown_pane`, `unsaved_changes`, `failed`. An `open` that
would replace unsaved editor work, or an agent `reload` of that editor, is refused;
save it or use a new pane instead of closing the editor to bypass the refusal.
Layout-changing agent commands are also refused while unsaved editors retain a
superseded visible layout (§8.2); they cannot write that stale layout back.
During whole-context retirement retention, `list` describes the current
authoritative tree and returns an empty `focusedPaneId`, not an old visible
editor's identity. Viewer-control mutations remain paused until the retained
local documents are closed.

Five rules bound what an agent can do:

- **One socket per daemon, and never a guessed one.** A remote user may have several
  CodeHarbor windows connected at once, each with its own `codeharbord`. Each mints a socket
  whose name carries a RANDOM token, reports it through `server.info.controlSocket`, and the
  client exports it into every terminal pane it attaches as `$CODEHARBOR_CONTROL_SOCKET`. A
  producer uses that variable and nothing else. The value must be a nonempty
  absolute path without NUL bytes; a missing or malformed value is refused before
  connection, because a derived or shared path reaches whichever daemon bound it
  first — with a different Dev Session active there the agent is told its own
  plainly-open session is not active, and with
  the same one active it silently rearranges the wrong window. The token is random rather
  than a pid because the path outlives the process (tmux cannot retrofit a live agent's
  environment) and a reused pid would hand a later daemon an earlier agent's commands. A path
  whose daemon is gone therefore resolves to nothing and is reported unreachable.
- **The active Dev Session only.** A command whose `devSessionId` is not the session on
  screen is refused with `not_active_session`. Only that session's tree is loaded, and
  applying a command to a layout nobody is looking at is worse than refusing it.
- **Through the UI's own path.** Every operation goes through the same
  `ViewerRegion`/`SessionLayouts` calls a click takes, so an agent cannot reach a layout the
  UI could not produce, and the result persists exactly as a user's edit does.
- **Bounded and answered.** At most 32 commands may be in flight (further ones are told
  `busy`), an unanswered command times out after 5 s, and every command receives exactly one
  answer — an agent's turn is blocked while it waits.
  Control requests and responses have a 64 KiB JSON-payload limit, excluding the
  terminating newline. A producer may finish sending its complete request while
  keeping the read side open for the asynchronous answer. Oversized results
  produce a bounded failure that warns the operation may already have completed;
  inspect the current viewer state before retrying.
  An unsupported request version is refused without serializing or echoing the
  supplied value, so deeply nested malformed metadata cannot crash the listener.
- **Identified.** A command carries the asking pane's `devSessionId` and `terminalId`, taken
  from the `OMP_DEV_SESSION_ID`/`OMP_TERMINAL_ID` the client exports into every terminal
  pane it creates (5.2). A process without them is refused with an explanation.

ONE CASE IS INHERENTLY AMBIGUOUS, and is documented rather than papered over. A tmux target
is server-minted and may be attached by two windows at once (5.2), which is the same terminal
pane shown twice. tmux's environment is per SESSION, so the last attaching window
sets `$CODEHARBOR_CONTROL_SOCKET` for future tmux-created children. Existing
shells and agents retain their own environment; launching another agent from an
old shell does not update that socket. There is no unique "own window" when both
show the same terminal; last-attach-wins governs new tmux children, not retroactive
changes to running processes. What the per-window socket does remove is
the case that IS a defect: a pane belonging to one window's own session reaching another
window. A deterministic answer for the shared case would need per-client tmux targets, which
would give up the shared-session behaviour 5.2 exists for.

The agent-facing surface is an MCP server (`codeharbor-mcp`) exposing `viewer_list`,
`viewer_open`, `viewer_split`, `viewer_focus`, `viewer_close` and `viewer_reload`, plus a
`codeharbor-view` CLI for shells and diagnostics. Installable skills live in `.claude/skills`
(Claude Code), `.agents/skills` (Codex, and Oh My Pi's agents provider) and `.omp/skills`
(Oh My Pi). MCP is the primary surface: a harness may sandbox a spawned shell away from a
Unix socket while launching its local stdio MCP servers outside that sandbox.

---

## 7. Viewer Architecture

### 7.1 Supported Inputs

Viewer panes should initially support:

```text
http://
https://
file://
codeharbor-internal://
```

Within CodeHarbor, `file://` always refers to the remote SSH server.

Relative paths resolve against the Dev Session repository root.

### 7.2 Arbitrary Websites

Viewer panes may display arbitrary websites, including authenticated services.

External websites must use a separate browser security context from privileged internal viewers.

External pages must not receive:

- Qt WebChannel access;
- SSH access;
- remote file access;
- internal application APIs;
- workspace secrets.

### 7.3 Browser Profiles

Use separate Qt WebEngine profiles for external pages and internal pages.

External pages may use persistent cookies and local storage but receive no privileged bridge.

Internal pages may use Qt WebChannel and controlled remote-file access through a custom internal URL scheme.

### 7.4 Remote `file://` Handling

Remote `file://` URLs must not be passed directly to Chromium because Chromium would interpret them as client-machine paths.

The address bar should display:

```text
file:///home/yc/project/README.md
```

Internally, the application may resolve it to:

```text
codeharbor-internal://file/<opaque-id>
```

The internal URL is an implementation detail.

### 7.5 Viewer Handler Registry

The initial extensibility mechanism is a lightweight handler registry.

Resolution is browser-first. Web navigation is the default disposition, and a more specialised handler only takes a
resource when it positively claims it:

1. `http` and `https` always resolve to direct web navigation. No other handler may intercept them.
2. `codeharbor-internal` resolves by explicit extension when it carries one, and renders as HTML otherwise.
3. `file://` resolves by directory, then by extension, then by well-known filename. The text editor is reached only
   on a positive match; it is never the fallback for an unrecognised resource.
4. Anything unclaimed becomes a download or metadata view, never an editor buffer.

A handler is therefore a delegate the browser hands a resource to, not a competing pane type.

Possible resolution types — the complete set the four steps above can yield, one
per line:

```text
DirectWebNavigation
InternalHtmlRenderer
TextEditor
ImageViewer
PdfViewer
DirectoryViewer
Download
Error
```

Opening a resource in the desktop's own application is **not** in that list. It is
an action the download/metadata view offers once resolution has already landed on
`Download` (see the Binary row below, and §4.3's viewer-region operations), not a
disposition a URL can resolve to.

Initial handlers:

| Handler | Inputs |
|---|---|
| Web | HTTP and HTTPS |
| Source editor | source code and text |
| Markdown | `.md`, `.markdown` |
| Structured data | JSON, YAML, TOML |
| Image | PNG, JPEG, WebP, GIF, SVG |
| PDF | PDF |
| Directory | remote directories |
| Binary | metadata and a download action |

Directory replies carry a host-local opaque request identity in addition to their
path. Only the current listing or directory-kind probe may consume its reply;
same-path reloads and another pane's requests must not publish stale results.
Remote HTML links to a fragment of the currently displayed internal document
navigate inside that document without publishing the opaque internal URL as a
new pane address.

**Markdown renders; it does not open in the editor.** A `.md` file resolves to a
rendered document, and its SOURCE is reached by "Open as -> Editor" (§4.3), which
is also how it is changed. The renderer is a web document like the terminal and
editor surfaces, and it follows the active theme live (§4.6).
Wide tables scroll horizontally within the table, without moving the surrounding text.

The rendered document's context menu offers Copy, Copy link address, Copy image,
and Select all where applicable. It does not offer Save Page or View Source for
the generated viewer page. Use "Open as -> Editor" for the remote Markdown source.

Markdown from the server is UNTRUSTED input: it may contain raw HTML, script
tags, event-handler attributes and `javascript:` or `data:` URLs. The rendered
HTML is therefore sanitised with a maintained sanitiser before it reaches the
document, the page's content policy forbids inline and injected script outright,
and the page may reach nothing but the internal scheme it was served from — no
network, no filesystem, no embedded frames. Sanitising strips the offending
construct and keeps rendering the rest: a document with one stray tag must stay
readable. The page's bridge to the application is deliberately minimal, and in
particular exposes no "read any path" call.

**Default handler per file type.** The table above is the DEFAULT mapping, not a
fixed one: the user may set which handler opens which file extension (§4.6). The
resolution order is an explicit "Open as" choice first, then the user's mapping,
then the built-in table. Only handlers that can actually display a file type may
be chosen for it — any extension may be opened as text or as a binary/metadata
view, while the display-specific handlers are offered only where they genuinely
claim the type, so a mapping cannot produce a broken pane. Extensions the built-in
table has never heard of are still mappable, because that is the case the setting
exists for. Changing the mapping applies to panes already open, not only to the
next file opened.

---

## 8. Remote File Editing

### 8.1 Editor

The text editor is one of the viewer pane's handlers (§7.5), not a separate kind of pane. A pane reaches it by
navigating to a `file://` URL that resolves to text; the pane keeps its address bar, its history, and its identity
throughout. Nothing in this section creates an "editor pane" as a distinct concept.

Text-based remote files should be editable in an embedded editor, preferably Monaco Editor.

```text
Qt WebEngine
    ↕ Qt WebChannel
Document-scoped EditorBridge adapter
    ↕
CodeHarbor Remote File Service
    ↕
Server filesystem
```

Monaco should provide syntax highlighting, find and replace, multiple cursors, folding, bracket matching, minimap, and future diagnostics integration.

Each trusted Monaco document receives a fresh `EditorPageBridge` adapter from its
controller, registered under a unique object name before opening or navigating.
The bundle URL names that adapter with `bridge=<id>`; there is no shared `"editor"`
alias. Retiring a document permanently disconnects its adapter's signals and
actions, so delayed callbacks cannot save to or receive contents from a replacement
file. Native editor callers continue to use the controller directly.
A fresh WebChannel is created for each replacement document, with its adapter
registered before binding the channel to the view. The old channel and its
document adapter are retired together.

A host-initiated renderer-page reload captures BOM/EOL-preserving buffer text in
memory before retiring the old page. It creates a fresh adapter without reopening
the remote file; readiness restores the buffer against the controller's current
baseline, revision and pending-save state, including saves settled during navigation.
The JavaScript-result boundary carries JSON-encoded capture text, decoded by the
host before restoration; returning raw text there can lose its leading BOM in
Qt's string conversion.
An asynchronous capture is admitted only while its recovery-context revision
still matches; a scope change during the capture cannot supply text to a new scope.
The retained RAM buffer survives failed, stopped or interrupted replacement pages;
delivery of a restoration signal alone does not consume it. A retry may reuse that
buffer without another DOM capture or reopening the remote file. It is released
only when known clean/saved, explicitly retargeted or content-reloaded, or destroyed.
This renderer-page restoration is distinct from choosing the conflict notice's
remote-file Reload action.

The pane toolbar may invoke reload while dirty only when the actual handler has a
`reload` function and `reloadPreservesDirtyContent === true`. `EditorPaneView`
explicitly opts in to this RAM-preserving path. Ordinary navigation, handler
replacement, non-preserving reload and destructive fallback paths retain their
existing guards; closing or explicitly reverting work retains its existing
confirmation/user-choice policy. This exception does not turn Reload into a
save, remote-file revert or permission to discard an unsaved buffer.

### 8.2 File States

Editable viewer panes should expose:

```text
Loading
Clean
Modified
Saving
Saved
Externally modified
Conflict
Read-only
Error
Disconnected
```

**Leaving unsaved work.** User-initiated desktop actions that replace or retire
the current workspace — session switching or retry, archiving the active session,
server connect/disconnect/update and window close — ask before discarding modified,
saving or conflicted editor buffers. The dialog offers Discard and Cancel, with
Cancel as the default; saving remains an explicit action the user can take first.
Each request owns a fresh modal and captures the exact dirty pane, handler,
controller, opened URL, server/session/layout context and explicit retirement state.
It separately captures the application's **current accepted peer identity**, not
just the document's frozen server id. Both accepted identities must be present
strings and equal, and both retirement states must be explicit booleans and equal.
A peer change, revalidation gap or newly retired document invalidates the question
even when profile/session/layout generation did not change.

Discard validates the complete document set, rejects stale/replacement/additional
documents or an old modal, and discards only those validated buffers immediately
before starting the possibly asynchronous action. Consent cannot carry forward to
replacement documents or another workspace. This is not an online-only rule: a
fresh question with an unchanged empty accepted identity may close or quit already
retired local documents while offline. Automatic reconnect and direct agent close
remain distinct paths (§6.8).

Automatic reconnect to the same server and Dev Session refreshes layout requests
without resetting pane ownership. Unchanged authoritative leaves retain their
editor and dirty RAM buffer. If a same-context remote layout removes a dirty
editor or changes its URL, the desktop retains the last visible tree as a local
display snapshot and shows a warning; the authoritative tree is already current.
Layout-changing palette/agent actions and stale URL/split/ratio/selected-pane
reports are blocked while that snapshot is held, rather than persisting it over
the server's newer tree.

Saving a conflicting editor until clean, or explicitly consenting to close its
retained local document, reconciles against the current authoritative tree.
Closing that old document never closes a same-id remote replacement. Other dirty
documents may still retain the remaining snapshot until they are resolved.

**Whole-context retirement.** An authoritative server/session or document-generation
change may retire the current desktop workspace without a user Discard. Before
changing the old pane's identity or recovery tags, the desktop permanently detaches
its dirty editor from native server access and retains the existing page/controller
with its original path, baseline, revision and dirty state. Clean old panes are
retired and pruned. The old text stays visible, copyable and locally editable with
a previous-workspace warning; it is not relabelled as a draft for the new workspace.
Save and Reload are unavailable, and no future document read/stat/write, recovery
operation, new watch or reconnect may use that detached controller.

The server/session selection, readiness and authoritative layout continue to advance;
only presentation of those old documents is retained. No new-owner pane is minted
or restamped into the retained cache. Confirmed local close removes only the old
retained document, never a same-id pane in the current authoritative tree. Closing
the last retained document reveals current authority. This is RAM retention, not
durable history, and does not extend the native mobile contract.

The sole remaining native I/O capability is resource cleanup: one owned active or
late-returning pending watch id may be unwatched through the captured old client,
only while its original issuing transport binding is still current and writable.
It must never cancel a same-looking subscription on a replacement peer. A fresh,
validated user Discard follows the immediate-reset rule above before its action;
there is no deferred permission to discard future documents.

Unsaved-file state should appear both in the pane header and in the Dev Session row.

> **Implementation status.** Only the pane header shows it. The row aggregation,
> `aggregateRowState()` in `src/models/SessionState.cpp`, takes six booleans — error,
> waiting-for-input, running, finished-with-unseen-output, connected, disconnected — all derived from
> terminal and coding-agent conditions. No file state is passed in, so an unsaved
> buffer never reaches the sidebar row. Tracked in `docs/PLAN.md`.

### 8.3 Remote File API

The currently implemented file RPC surface is:

```text
stat(path)
readFile(path, offset?, length?)
writeFile(path, content, expectedRevision, encoding?, mode?)
watch(path)
unwatch(subscriptionId)
resolvePath(path, base?)
listDirectory(path)
```

`offset` and `length` are non-negative byte ranges. `encoding` is either
`utf-8` or `base64`; base64 input is checked against the complete alphabet,
padding grammar, and group length before it is decoded. Malformed base64 is
reported as an **Invalid params** RPC error, not as an internal server error.
`mode` is an optional POSIX mode used, among other things, for private recovery
snapshots.

`readFile` replies include a required boolean `truncated`; a missing flag is not
evidence of a complete document. Successful `writeFile` replies carry a nonempty
revision usable by the next guarded save. An empty revision is reserved for a
create-only request, not a successful save result. The native mobile service
refuses these malformed replies instead of displaying potentially incomplete
bytes or turning a later save into an unintended create-only operation.

The server refuses a full read or requested range over 16 MiB, and refuses a
serialized `readFile` response (regardless of content encoding) over 15 MiB. A
serialized `listDirectory` response also has a 15 MiB limit. These refusals use
the resource-limit error described in §10.3 rather than returning partial data.

The editor's initial editing support requires:

```text
stat
readFile
writeFile
watch
resolvePath
```

`listDirectory` supports the remote directory viewer, and `unwatch` releases a
watch subscription when a pane closes.

These operations remain planned rather than registered RPC methods:

```text
createFile(path)
createDirectory(path)
rename(source, destination)
copy(source, destination)
delete(path)
```

There is no MIME-type call, and none is planned. The client picks a viewer by
file extension in `ViewerHandlerRegistry`, and the one place a real content type
is needed — serving bytes to the embedded browser — reads it from Qt's own MIME
database in `src/viewers/InternalUrlSchemeHandler.cpp`. A server-side table
existed for a while and was never called by anything; it has been removed.

### 8.4 Revision Tokens

Every read should return a revision token. Every save includes the revision originally loaded. The server rejects the save if the remote file changed.
Tokens are opaque metadata revisions, not content hashes: the implementation
includes device and inode identity as well as timestamps and size, so matching
inode numbers on distinct filesystems do not alias.

### 8.5 Atomic Saves

Saving should be atomic:

1. verify the expected revision;
2. create a temporary file in the same directory;
3. write the new contents;
4. preserve mode and relevant metadata;
5. flush the file and its metadata;
6. publish atomically: rename over an existing file, or use a no-clobber hard link for a create-only save;
7. return the new revision.

The returned revision belongs to the file actually written. The service keeps
that file open across publication and reads its metadata through the open handle,
not through a fresh lookup of the requested path. A concurrent path replacement
or symlink change must not supply another file's revision and allow a later save
to overwrite content the editor never loaded.

A create-only save (`expectedRevision: ""`) publishes the flushed temporary inode
with a same-directory hard link and then removes the temporary name. A competing
creation produces a revision mismatch rather than being overwritten. This requires
a filesystem that supports hard links; unsupported filesystems fail visibly rather
than falling back to a clobbering rename.
A dangling-symlink create may resolve a missing final destination, but must not
collapse `..` across a missing intermediate component and report success at an
unrelated sibling while the requested path remains unresolved.

Existing-file replacement still uses a final revision check followed by rename.
Those two operations are not an atomic compare-and-replace against unrelated
external writers; the check narrows, but cannot eliminate, that last race window.

### 8.6 Conflict Handling

When the remote file changed after being opened:

```text
File changed externally.

[Compare] [Reload] [Overwrite] [Save As]
```

CodeHarbor must never silently overwrite a changed remote file.

> **Implementation status.** The conflict notice in `src/web/editor/src/index.ts` offers
> **Reload** and **Overwrite** only. **Compare** would need a diff view, and **Save As**
> a "write this buffer to a different path" call; neither has a method on the C++ editor
> bridge (`src/editor/EditorController.h`), so neither button can be wired yet. The
> mandatory sentence above still holds: an overwrite happens only when the user asks for
> one. Tracked in `docs/PLAN.md`.

### 8.7 Remote File Watching

File watching runs on the server, with polling as a fallback.

The editor subscribes to changes: clean buffers may reload automatically, while
dirty buffers report divergence without replacing unsaved work. Watch-loss
notifications also cause the editor to reconcile its file state.

Automatic watch-driven refresh for Markdown previews, images, PDFs and directory
listings remains planned. Those desktop viewers currently refresh through the
pane's explicit Reload action, not through a live source subscription. A Markdown
theme change re-renders its cached source; it does not fetch changed file bytes.

Watch changes are sent as the id-less `file.watchEvent` notification. If the
client stops reading, the daemon coalesces pending events by subscription and
path in a bounded queue (at most 512 entries and 1 MiB). Events that still
cannot fit are dropped and reported through `file.watchEventsLost`, naming the
subscriptions whose paths must be re-read. The daemon also refuses a 513rd
live watch with the resource-limit error.

### 8.8 File Type Behavior

| Type | Default behavior |
|---|---|
| Source code | Monaco editor |
| Plain text | Monaco editor |
| Markdown | rendered document; "Open as → Editor" opens the source |
| JSON, YAML, TOML | Monaco editor |
| HTML | source editor or rendered page |
| Images | image viewer |
| PDF | PDF viewer |
| Directory | remote directory browser |
| Binary | metadata and a download action |
| Very large text file | no streaming viewer yet; oversized inline reads are refused with “file is too large to display inline” |
| Anything not matched above | metadata and download view. The editor is reached on a positive match only, never as a fallback (§7.5). |

---

## 9. Working Directory Semantics

Each Dev Session has:

```text
repositoryRoot
defaultWorkingDirectory
```

Usually both are identical.

New terminal panes default to the Dev Session working directory.

Relative viewer paths resolve against the repository root.

Paths outside the repository root are allowed, but the UI should indicate that the file is outside the project.

---

## 10. Remote Service

### 10.1 Purpose

A small remote service, `codeharbord`, should handle remote workspace operations.

```text
Qt client
    │
    │ SSH
    │
    ├── terminal PTY channels
    ├── codeharbord RPC channel
    └── agent-status channel
             │
             ▼
       SSH development server
             │
             ├── codeharbord
             ├── tmux
             ├── repositories
             └── agent adapters
```

The service may be launched over SSH:

```bash
codeharbord rpc --stdio
```

It does not need to run permanently.

The stdio daemon closes its watch handles and exits cleanly when stdin reaches
end-of-input or when it receives `SIGHUP`, `SIGINT`, or `SIGTERM`; it does not
need to remain running between SSH sessions.

### 10.2 Responsibilities

`codeharbord` handles:

- workspace database;
- groups and sessions;
- viewer and terminal definitions;
- layout persistence;
- file reads and writes;
- file watching;
- directory listings;
- tmux discovery, including each pane's last-output time (§ 6.6);
- agent-status events;
- session recovery.

Git metadata integration remains planned and is not currently exposed by the
remote service.

### 10.3 RPC

The wire protocol is JSON-RPC 2.0 carried as newline-delimited JSON on the RPC
channel's stdin/stdout. The rules below are the ones the implementation
(`remote/src/codeharbord.ts`, with the shared constants in
`remote/src/rpc-types.ts`) actually enforces:

- **One request per line, one response per line.** Each line is one complete
  JSON-RPC request object.
- **No batch requests.** A JSON *array* of request objects is deliberately
  unsupported: it fails the request-shape check and is answered with a single
  Invalid Request (`-32600`), never with an array of responses. The only client
  writes one request per line and correlates replies by `id`.

- **Frames are bounded.** An input or output JSON line over 16 MiB is not
  accepted; the daemon drops the transport instead of buffering an unbounded
  request or response.
- **Native-client JSON depth is narrower than server storage.** Qt's
  `QJsonDocument` accepts at most 1024 nested containers, counting the complete
  RPC envelope, and rejects a 1025th container. A native client rejects such a
  frame, fails its pending calls and retires that transport; it does not truncate
  the value or continue consuming trailing frames from the rejected channel.
  The stack-safe Node encoder and opaque workspace storage do not impose that
  same nesting cap. JSON a Node client can store and read is therefore not
  necessarily loadable by the native Qt client; normalize or remove unsupported
  deeply nested stored values using a compatible client before loading them there.
- **Blank lines are ignored.** A line containing no non-whitespace character is
  skipped silently and produces no response, so stray separators are harmless.
- **Unparseable or structurally invalid input is answered with `id: null`.**
  Malformed JSON yields Parse error (`-32700`). A decoded value that is not a
  request object — wrong or missing `jsonrpc`, a non-string `method`, or an `id`
  that is neither a string, a number, nor `null` — yields Invalid Request
  (`-32600`). Both use `id: null` because no usable request id could be recovered.
  Note that an explicit `"id": null` IS a legal id and is echoed back as such.
- **`params`, when present, must be an object or an array.** A primitive or `null`
  is rejected up front with Invalid params (`-32602`) rather than failing later,
  confusingly, inside a method handler.

- **Invalid parameters are client errors.** A malformed field, including
  malformed base64 content or a wrong field type, is answered with Invalid
  params (`-32602`), not Internal error (`-32603`).
- **Unknown method** yields Method not found (`-32601`), and it outranks bad
  params. An exception escaping a handler yields Internal error (`-32603`).
- **A notification never receives a response.** A request with no `id` member is
  dispatched for its side effects only and answered with nothing at all, whether it
  succeeds, hits an unknown method, or throws. Server-initiated messages use the
  same id-less form — see the `file.watchEvent` notification in section 8.7.

- **Backpressure.** The daemon starts independent handlers as input lines arrive,
  so replies may be written in completion order and are correlated by id. If
  stdout is stalled, responses wait in a separate bounded queue of at most 512
  responses and 16 MiB of encoded lines; crossing either bound closes the
  transport rather than growing memory without limit.

- **Application-level failures use JSON-RPC's implementation-defined
  `-32000..-32099` range.** Each code has a constant in `remote/src/rpc-types.ts`
  mirrored in C++ in `src/remote/RpcTypes.h`, and `remote/test/rpc-mirror.test.ts`
  fails if the two sides drift apart. Three are defined:
  - **`-32001`, revision mismatch** (`RPC_REVISION_MISMATCH` / `kRevisionMismatch`),
    returned for a `file.writeFile` whose `expectedRevision` no longer matches the
    file (sections 8.4 and 8.6).
  - **`-32002`, database busy** (`RPC_DATABASE_BUSY` / `kDatabaseBusy`), returned
    for a workspace write that could not take the server database's write lock
    before the busy timeout ran out (section 11.1).
  - **`-32003`, resource limit** (`RPC_RESOURCE_LIMIT` / `kResourceLimit`),
    returned when the parameters are valid and nothing was applied, but the
    server refuses to answer at that size: a `file.readFile` full read or
    requested range over 16 MiB, a serialized read response over 15 MiB, a
    `file.listDirectory` whose serialized listing would exceed 15 MiB, or a
    `file.watch` past 512 live subscriptions (sections 8.3 and 8.7).

- **Liveness heartbeat.** JSON-RPC has no keep-alive of its own and a half-open
  SSH channel can stay silently "open" for hours, so the client probes the
  daemon with a `ping` request every 15 seconds once a transport is wired. Any
  inbound bytes at all count as liveness. After four consecutive intervals in
  which nothing was read — roughly a minute — the transport is declared lost:
  every pending call fails with the same transport error a real disconnect
  produces, and the reconnection ladder of section 5.6 takes over. An interval
  whose probe could not even be written counts as a silent one, because a failed
  write is not evidence of a live peer.

---

## 11. Persistence

### 11.1 Server Database

The authoritative SQLite database lives on the server.

Suggested location:

```text
~/.local/share/codeharbor/codeharbor.sqlite
```

The schema's metadata tables are:

```text
schema_version
server_identity
```

The domain tables are:

```text
groups
dev_sessions
viewer_panes
terminal_panes
session_layouts
server_profiles
server_settings
app_settings
```

`server_identity` is the stable server-owned id returned by `server.info`; it
is not a client profile id. `schema_version` records the migration level.
Lookup indexes are kept separately in `remote/sql/indexes.sql` and are applied
on every database open, including databases already at the current schema
version.

Layout persistence stores opaque, byte-bounded JSON; successful storage is not a
certificate that the Qt client can parse or render that representation. In
particular, the native parser's 1024-container limit applies to the whole response,
not just the stored tree (§10.3). The server preserves its existing JSON domain
rather than silently truncating data or narrowing all callers to the native
parser's limit.

The `dev_sessions` table carries `pinned` (§4.2) and `archived` (§4.2). `pinned` arrived with schema version 5; a
version 4 database gains the column with a default of "not pinned", so nothing already stored is lost and every
existing session simply starts unpinned. The workspace schema version is stated in the server's schema file, in
the daemon, and in the client's `WorkspaceDb::kSchemaVersion`, and those must move together; only the daemon
migrates, and the client's copy records what it expects to find. Note this is NOT the version that gates
compatibility — that is the separate RPC schema version (§10.3).

The current workspace schema is **6**. Its ordered repair reaches databases that
an earlier build already stamped as version 5: correcting the historical v3/v4
functions alone cannot repair a file whose upgrade fast path skips those steps.
Version 6 first drops removable named obsolete display-name uniqueness rules
(including partial, reversed-column and redundant variants), so a rule filtered
on NULL targets cannot reject the temporary vacating needed by target repair.
It then repairs targets and installs global `tmux_target` uniqueness only when
that full rule is missing, before performing any required table rebuild to remove
a table-level obsolete label constraint. It does not rerun v3's display-name
deduplication or add a new label constraint. Valid duplicate labels, pane ids,
layouts, metadata and legacy orphan rows are preserved.

The upgrade runs under `BEGIN IMMEDIATE`, rereads the version while locked and
records version 6 in the same transaction as the repairs. A failure rolls back
target/schema/version changes, with foreign-key enforcement restored afterwards.
Already-current opens use the existing no-migration-write-lock fast path, and
repeated opens do not repeat the repair.

Historical v4 and current v6 terminal-table rebuilds also preserve unrelated
same-table named index and trigger DDL, replaying indexes then triggers only after
row copy and table swap. The copy itself therefore produces no new audit-trigger
events; genuine target-repair UPDATEs may still invoke existing UPDATE triggers.
A named full target-uniqueness rule is retained rather than duplicated by an
implicit one. Replay or final version-record failure rolls the whole migration
back. This is not a compatibility promise for arbitrary extra custom columns or
unrelated table-level constraints.

Persisted migration levels must be nonnegative safe integers; malformed metadata
is refused before migration rather than relabelled as current (version 0 remains
supported). Historical terminal-identity migrations require full uniqueness of
`tmux_target`, not a partial unique index, and remove all obsolete uniqueness
constraints on the pair of Dev Session and display name, including partial or
reversed-column indexes. Display names are not terminal identities.

### 11.2 Local State

The client may store only:

- SSH server connection profiles;
- window geometry and region widths;
- client display preferences (theme, group-colour palette, toolbar order, terminal text size and rendering
  resolution) — see §4.6;
- which Dev Session was last open, per server, and which pane the user was last working in (§4.5);
- whether the sidebar's pin filter is on, and whether archived sessions are shown;
- which handler opens which file type (§4.6);
- SSH-agent or credential-store references;
- one copy of an SSH private key, per key the user has explicitly asked to keep, and only within every
  limit stated in this entry: the copy is made by a user action and is opt-in for that one key, never a
  default and never implied by saving a profile; it is written only into storage private to this
  application, in a file whose permissions permit the owner to read and write it and nobody else; it is
  excluded from operating-system backup, so keeping it on this device does not copy it off the device; and
  the surface that offers to keep it also offers to delete it, which removes the file. Anything the user
  has not asked to keep is not kept;
- browser cookies and cache;
- the bounded native PDF rendering cache described below;
- temporary reconnect state.

The client must not store project repositories or project files, except for the
narrow native-PDF rendering cache described below.
The current profile store records connection metadata (including host, port, user,
remote Node path, repository root, and an optional local identity-file path) but
never stores a password, passphrase, repository, or project file. Private-key
bytes are stored only by the per-key copy the list above permits, under all of
that entry's limits, and never as a side effect of saving a profile.

For an isolated **desktop** GUI run, `CH_SETTINGS_PATH` selects one absolute local
INI file shared by profiles, preferences (`AppSettings`) and UI state. Unset
preserves the normal native settings backend; explicitly setting an empty or
relative value is a startup error before any of these stores are constructed.
With that override, the external WebEngine profile's persistent data and disk
cache use `<CH_SETTINGS_PATH>.webengine/data` and `.../cache`, installed before
the profile enables persistence or serves a page; unset retains normal native
browser storage. The privileged internal profile remains off-the-record.
Use a fresh private file/root, not an existing user store or an untrusted path:
these configuration paths are not a symlink/ownership-validation sandbox.
This does not redirect SSH trust files, saved key files or all other local data.

If profile persistence fails, the client reports the failure rather than claiming
the edit was saved. The in-memory edit remains available for connecting and retrying;
it is not confirmed durable until a later save succeeds. A successful write made
without the interprocess merge lock is a separate, explicitly reported degraded
save, not a substitute for reporting an actual storage failure.

**Native PDF rendering exception.** The native viewer keeps a remote PDF of at most
8 MiB in a per-service `QTemporaryDir` under
`QStandardPaths::CacheLocation/pdf-spool-XXXXXX`, named inside it by the remote
path's SHA-256 hash. Android/iOS put that cache inside the app sandbox. Directory
permissions are checked as owner-only (0700); files are atomically published with
checked owner-only permissions (0600) before any document bytes are written.
The complete bytes are needed while the PDF pane is open for on-demand rendering;
they are not a durable project copy, export, or file passed to an OS handler.
The native decoder is closed before its rendering file is removed, including
peer retirement and deferred page destruction. QtQuick PDF's empty `source`
assignment is not sufficient to close it. The service's native source bridge
loads only its own current rendering files and supports reopening the same URL.
Retarget/pane teardown removes that pane's file; peer change/loss and client or
service destruction remove only the service's owned directory. There is no global
startup sweep or orphan reclamation. A crash, forced termination or failed removal
can leave full PDF bytes in the private cache until OS eviction; there is no
secure-erasure or guaranteed crash-cleanup promise.

The mobile clients reuse the same profile store and client-local last-open-session
and last-used-pane keys (§4.5, via `ch::UiStateStore`). An imported SSH key is held
in memory for the session, referenced where the user keeps it, or — if the user
asks for that one key — copied into app-private storage under the limits above.
See the mobile note in §12.1. The native PDF rendering cache is the separate,
narrow project-byte exception described above.
The identity-file entry a mobile profile records is either the user-managed key
reference or the app-private path of a key explicitly saved on this device; a
session-only import has no durable reference and records an empty value. Neither
case stores key bytes in the profile. App-private absolute paths are tied to that
device and app container, not portable credentials or a container-migration scheme.

### 11.3 Unsaved Recovery

Unsaved buffers must be recoverable after client failure.

Recovery snapshots are stored on the server in a dedicated directory under its
user-data location. `server.info.recoveryDir` reports that absolute directory
(`$XDG_DATA_HOME` or `~/.local/share`, plus `/codeharbor/recovery`). Each snapshot
belongs to the complete scope: accepted server identity, Dev Session, logical
viewer-pane identity and opened remote file path.

```text
<recoveryDir>/scope-v1-<SHA-256 of the length-framed scope>
```

`EditorController::updateRecoveryPath()` in `src/editor/EditorController.cpp`
hashes the four UTF-8 fields, each preceded by its byte length. This is a
deliberate choice over a directory beside the edited file or a raw pane-id key:

- One file per complete scope, not per recyclable pane label alone. Different
  sessions or files cannot collide just because a pane label was reused; two
  panes editing the same file keep independent snapshots. No snapshot appears
  inside the user's repository as an untracked file.
  Concurrent windows editing the same logical pane and file share one
  last-successful scoped snapshot, not separate per-window copies or a history registry.
- The base directory is chosen by the SERVER, not derived from the client's own
  data location. Recovery writes are remote (section 8.3 `writeFile`), so a
  client-derived path could name a directory that does not exist, or belongs to
  a different user, on the server; a server-reported directory is correct on any
  host. A server too old to report `recoveryDir` leaves the client with recovery
  disabled rather than guessing a path.
- Each versioned snapshot is self-describing: server, session, pane and remote
  file path must all match the current scope before its buffer can be offered.
  Unscoped legacy raw-pane-id records are ambiguous and are never probed,
  migrated or removed. There is no fallback to guessed identities.
  Foreign or unsupported versioned records are likewise never adopted, overwritten
  or cleared as though they were an empty current slot.
- The snapshot is written and read through the ordinary remote file methods of
  section 8.3 (`stat`, `readFile`, `writeFile`) and guarded by the same revision
  tokens as a normal save (section 8.4), so concurrent writers cannot destroy
  each other's snapshots.

Hosts supply explicit accepted server/session/pane snapshots through EditorFactory;
the opened path supplies the fourth component. Missing or partial scope disables
recovery visibly. `acceptedServerId` is distinct from the retained display/workspace
server id: it is empty while connecting, revalidating, disconnected or lost, and
on an unverified manual switch. It is published only after current `server.info`
identity and recovery-directory metadata are accepted, before releasing readiness.
Scope changes retire in-flight recovery operations so their replies cannot adopt
an old slot's revision or clear a replacement scope's snapshot. This does not
discard the dirty in-memory buffer preserved during same-server reconnect (§8.2).
A document initially lacking context may bind when its first complete tuple
arrives. Transient acceptance loss disables recovery I/O without changing that
bound document or discarding its RAM; restoration of the same tuple re-enables it.
A genuinely different complete tuple leaves the old document recovery-unavailable
until an explicit open binds the new document. It does not automatically reopen,
discard, or snapshot the old buffer into that other scope.
These transient rebinding rules do not reauthorize a desktop controller permanently
detached by whole-context retirement (§8.2). Its original tags remain frozen and
recovery I/O stays disabled even if a matching tuple becomes active again.

A recovery offer must still belong to the untouched buffer that started its
probe. Editing or saving while the probe is in flight prevents an old snapshot
from being offered over newer work. Clearing a discovered snapshot uses the
revision returned with its bytes, never the earlier existence check's revision.

The recovery offer presents **Restore** and **Not now**. Restore places the scoped
copy into the editor as unsaved work, not a write to the remote saved file.
Not now only dismisses the offer: the saved file is unchanged and the recovery
copy is not deleted. An unchanged copy may therefore be offered again on reopen.
This is one latest scoped snapshot, not a history: newer edits can replace that
copy before a successful save, so deferral does not promise retention until saving.

Recovery reads use 2 MiB byte ranges and assemble at most 16 MiB, separately from
the editor's 8 MiB main-file limit. All ranges must share a revision; a final
size/revision check rejects a changed or incomplete multi-range snapshot.
Decoding happens after byte assembly so a UTF-8 character split between ranges
is preserved. This avoids the daemon's 15 MiB serialized-read-response limit
without increasing its 16 MiB raw request limit. Snapshots whose serialized
write request exceeds the existing transport limit still cannot be persisted;
the read fix does not promise otherwise.

Confidentiality comes from the file mode: each snapshot is written with mode
`0600` through `writeFile`'s optional `mode` parameter, so it is readable and
writable by its owner only, regardless of the process umask. The recovery
directory itself is created by `writeFile`'s recursive parent creation at mode
`0700` (`remote/src/files.ts`).

---

## 12. Security

### 12.1 SSH

Requirements:

- host-key verification;
- persistent known-hosts store;
- fingerprint prompt for unknown hosts;
- unconditional refusal of a changed host key. When the known-hosts store already
  trusts a host but under a DIFFERENT key — including the same key presented under a
  different algorithm — the connection is refused outright and the user is never
  offered a way to approve it. `SshConnectionPool::verifyHostKey()` in
  `src/ssh/SshConnectionPool.cpp` consults the user-decision callback only for a host
  that is not in the store at all. A user who genuinely needs to accept a new key for
  an already-known host must edit the known-hosts file deliberately, outside
  CodeHarbor; that friction is the point — an in-app "approve" button on this path is
  exactly what a man-in-the-middle needs;
- SSH agent preferred;
- password or key passphrases stored only in the operating-system credential store;
- no credentials stored in the workspace database.

> **Implementation status.** No credential store is integrated. A password or
> key passphrase is prompted for, handed straight to libssh for that one
> authentication attempt, and then discarded; nothing about it is written
> anywhere. The profile store (`src/app/ServerProfiles.h`) applies a field
> whitelist that drops a stray `password`/`passphrase` key before writing, so a
> secret cannot reach disk even by accident. For passwords and passphrases the
> requirement above is therefore met in its strong form — no secret is persisted
> at all — at the cost of retyping it each connection.
>
> **On Android and iOS** the passphrase rule is unchanged, but the KEY has a
> third path, because a phone has no `~/.ssh` to have put one in and no ssh-agent
> to ask: `SSH_AUTH_SOCK` is unset, `QDir::homePath()` is the app sandbox, and
> the platform pickers hand an app a document rather than a directory it may
> enumerate. `ch::MobileKeyStore` (`src/mobile/MobileKeyStore.h`) offers exactly
> these three credential paths and no fourth:
>
> 1. **In memory for the session** — the default, and what an import does unless
>    the user asks for more. A key pasted or picked is retained in session memory
>    and handed to libssh through `SshConnectionPool::setInMemoryIdentity()`.
>    Disconnect/`forgetSession()` clears the store's memory and installed identity;
>    retaining that identity while connected permits reconnect. Overwriting owned
>    buffers is best effort, not a guarantee that QML, libssh or allocator copies
>    are erased. Nothing is written, not even temporarily, unless the user opts
>    into the per-key on-device copy below.
> 2. **A reference to the key where the user keeps it** — the key stays in the
>    user's OWN storage and the client persists only a REFERENCE to it (an
>    Android persistable document-URI grant, an Apple security-scoped bookmark,
>    or a plain path), in the existing `identityFile` field §11.2 already
>    permits; the bytes are re-read into memory at connect time.
> 3. **A copy on this device** — `saveKeyOnDevice(name)` writes the already
>    imported in-memory key into app-private storage, `isSavedOnDevice(name)`
>    reports whether a key is there, and `forgetSavedKey(name)` deletes the file
>    and drops the in-memory copy. This is opt-in for the one named key: an
>    import never saves by itself, and `keyInfo(name)` carries a `saved` bool so
>    the UI can only ever offer it as a deliberate extra step.
>    If deletion fails, the saved entry remains visible so the user can retry;
>    the in-memory key and installed SSH identity are still cleared. A copy
>    already removed outside the app is treated as deleted.
>    Its app-private path can be saved in a profile and re-adopted on reopening;
>    this does not turn it into an external reference or change its deletion policy.
>    The imported RAM copy may remain until session cleanup. Deleting the saved
>    file is not a promise of secure flash erasure or removal of other copies.
>
> The copy lives in `QStandardPaths::AppDataLocation` + `/keys`, a directory
> created owner-accessible only, one file per key, written with `QSaveFile` so a
> half-written key never replaces a good one and with permissions restricted to
> owner read/write (0600). It is kept out of operating-system backup at both
> ends: Android sets `android:allowBackup="false"`
> (`packaging/android/AndroidManifest.xml:111`), and on iOS the file gets
> `NSURLIsExcludedFromBackupKey`, so a saved key does not ride an iCloud or
> adb backup off the device. Key bytes do not reach QSettings or logs and are not
> exposed as a QML property. QML can read key names, status and durable references,
> including the app-private saved-key path; those references are not key material.
>
> A saved key deliberately outlives the session: `forgetSession()` still wipes
> in-memory keys, any armed passphrase and the pool's installed identity —
> `MobileAppController::disconnect()` calls it — but it does not touch the files,
> because a key the user asked this device to keep is not session state. Removing
> it is `forgetSavedKey()`, from the UI. `allKeyNames` therefore lists saved keys
> alongside the session's, so a key kept on a previous launch is there to select
> without importing it again.
>
> **What this costs.** For a saved key there is now private-key text on disk,
> protected by the app sandbox, owner-only permissions and backup exclusion, not
> a keychain or Keystore. CodeHarbor adds no encryption, but saving preserves any
> encryption already present in the imported OpenSSH/PEM key. Someone able to read
> the app's files can obtain that stored text: an unencrypted key needs no further
> secret, while an encrypted key still needs its passphrase. Passphrases are never
> persisted, so saving an encrypted key does not remove the need to retype one.
>
> **The alternative that needs no relaxation** stays available and is the
> recommended one for a pasted key: export it, on the user's action, to a
> document location the USER chooses through the platform picker, and keep only
> the reference (path 2). That is compliant by construction — the bytes live in
> the user's own storage under the user's own management, exactly as on the
> desktop, and §11.2 needed no new entry for it. Path 3 exists for the user who
> wants no second store to manage; it does not replace this one.

### 12.2 Viewer Isolation

External websites must not receive Qt WebChannel objects, SSH functionality, remote filesystem access, internal application APIs, agent-status APIs, or workspace secrets.

Internal viewers must use a separate WebEngine profile.

The native mobile web viewer has no WebEngine profile. It must install its
Android/Darwin navigation and new-window guard on the marker-identified native
view before loading an untrusted HTTP(S) URL. Non-HTTP(S) navigation must not reach
an operating-system handler, and file/content resource access is blocked. A
missing, unsupported, failed or lost guard refuses browsing visibly rather than
falling back to an unguarded native view. Platform HTTP transport restrictions
remain in effect; see DEVELOPMENT's mobile viewer constraints.

### 12.3 Logging

Do not log by default:

- terminal input;
- terminal output;
- file contents;
- agent prompts;
- SSH credentials;
- browser cookies.

### 12.4 Client Filesystem

CodeHarbor must never interpret `file://` as a client-local file.

Client-side file pickers should not be used for project operations.

---

## 13. Web Uploads and Downloads

Arbitrary websites are rendered locally by Qt WebEngine, even though development state is remote.

### Downloads

Preferred behavior:

- intercept the download;
- prompt for a remote server destination;
- stream the downloaded content to the server;
- avoid writing it to client disk.

### Uploads

Preferred behavior:

- replace or intercept the client-side file picker where possible;
- allow selecting a file from the SSH server;
- stream selected bytes through client memory if required;
- do not persist the file to client disk.

These are target behaviors rather than current download/upload plumbing: the
client currently renders the external page in Qt WebEngine but does not yet
intercept its download destination or replace its file picker with an SSH-backed
picker.

A fully server-side browser would require remote Chromium and display streaming, which is outside the initial scope.

The practical invariant is:

> All development files, commands, terminals, and persistent workspace state are server-side. The client renders and transports data.

---

## 14. Code Architecture

This section was written as a proposal. It is kept up to date with the tree as
built, so it describes what exists rather than what was once suggested.

```text
src/
├── app/
├── models/
├── persistence/
├── ssh/
├── terminal/
├── viewers/
├── remote/
├── editor/
├── agent/
├── qml/
├── mobile/       native single-pane Android/iOS presentation
├── vt/           in-process terminal emulator for the mobile client
└── web/
    ├── terminal/
    ├── markdown/
    └── editor/
```

Remote component:

```text
remote/
├── src/
│   ├── codeharbord.ts        RPC service (JSON-RPC 2.0 over newline-delimited JSON)
│   ├── rpc-types.ts          request/result shapes shared by the RPC modules
│   ├── files.ts              file.* methods: stat/readFile/writeFile/resolvePath/watch/unwatch/listDirectory
│   ├── workspace.ts          workspace.* methods over the SQLite database
│   ├── tmux.ts               tmux.* session discovery/kill/pane-activity methods
│   ├── validate.ts           request-parameter validation helpers
│   ├── events.ts             agent event schema + socket-path resolution
│   ├── bridge.ts             agent event relay
│   ├── control.ts            agent viewer-control socket + wire contract (§ 6.8)
│   ├── control-client.ts     the producer half of that channel
│   ├── adapters/             pi-family.ts (shared Pi mapping), oh-my-pi.ts,
│   │                         pi.ts, claude-code.ts, types.ts, index.ts (registry)
│   ├── hooks/                oh-my-pi-extension.ts (the module Oh My Pi loads),
│   │                         oh-my-pi-hook.ts (the shell-out CLI form),
│   │                         bridge-emit.ts (the producer half both share)
│   ├── mcp/                  server.ts (codeharbor-mcp: the viewer_* tools)
│   └── tools/                viewctl.ts (codeharbor-view: the shell face)
└── sql/                      schema.sql, indexes.sql
```

Technologies actually used:

- Qt 6 (floor 6.10);
- Qt Quick and QML;
- C++20;
- Qt WebEngine;
- Qt WebChannel;
- libssh (runtime floor 0.11.2; exactly 0.12.0 is warned about and gets the
  ML-KEM subtraction workaround; the Windows vcpkg overlay is separately pinned
  to 0.12.2);
- xterm.js;
- Monaco Editor;
- SQLite, on the server only — the workspace database is opened by
  `codeharbord`, never by the client, so the client links no Qt SQL module
  (§ 11.2, *Local State*);
- CMake (floor 3.25) and Ninja;
- Node.js (floor 23.6) and TypeScript for `remote/` and `src/web/`.

---

## 15. Keyboard Shortcuts

Implemented bindings:

```text
Ctrl+Shift+P    Command palette
Ctrl+Shift+O    Connect to Server…
Ctrl+Shift+R    Refresh Workspace
Ctrl+Shift+W    Close Window
Ctrl+,          Settings
Ctrl+S          Save active remote file (inside the focused editor)
Ctrl+Shift+C    Copy the selection (inside the focused terminal; ⌘C on macOS)
Ctrl+C          Copy the selection, if there is one, and clear it; otherwise the
                interrupt (inside the focused terminal; never on macOS, where
                Ctrl+C is always the interrupt)
Ctrl+V          Paste the clipboard (inside the focused terminal; Ctrl+Shift+V is
                the same; ⌘V on macOS, where plain Ctrl+V stays the ^V byte)
```

`Ctrl+Shift+P` opens the palette (`activationSequence` in
`src/qml/CommandPalette.qml`; Qt maps `Ctrl` in a key sequence to Command on macOS,
so it is `⌘⇧P` there). `Ctrl+Shift+O`, `Ctrl+Shift+R`, `Ctrl+Shift+W` and `Ctrl+,` are
`shortcut` entries on the command list in `src/qml/Main.qml`, which the palette
turns into real window-wide `Shortcut` objects, so they fire whether or not the
palette is open. `Ctrl+S` is registered on the Monaco instance itself in
`src/web/editor/src/index.ts`, so it applies to the focused editor rather than
window-wide. `Ctrl+Shift+C`, `Ctrl+C`, `Ctrl+V` and `Ctrl+Shift+V` are likewise the terminal
page's own, so they apply to the focused terminal and leave the rest of the window
alone; they are the keyboard half of the terminal's mouse and clipboard rules
(§5.7).

Two of these deviate from the plain sequence this section originally suggested,
for the same reason: a window-wide `Shortcut` is matched before the key ever
reaches the focused item, and every terminal pane hosts a real shell.
`Ctrl+R` is reverse-history-search there, and `Ctrl+W` is delete-word, so
**Refresh Workspace** is `Ctrl+Shift+R` and **Close Window** is `Ctrl+Shift+W`.
`Close Window` exists as a binding at all because the window is frameless and
therefore has no window-manager close button of its own.

Being frameless also means the window must ask the SYSTEM to move and resize it rather than repositioning
itself, or it loses every gesture the window manager attaches to those operations — on Windows, dragging to the
top to maximise, to a side to half-tile, and the snap-layouts flyout on the maximise button. Qt's
`startSystemMove()`/`startSystemResize()` provide the portable half. On Windows a frameless window is also
created without the native style bits the shell requires before it will snap a window at all, so the client
restores those (keeping the caption itself absent) and answers the hit test for its own maximise button, which
is what the snap-layouts flyout is attached to. Nothing about this changes behaviour on Linux or macOS.

Every remaining command — splitting a viewer or terminal pane, closing a focused
pane, disconnecting from the server, marking agent output seen — is reachable
through the palette only and carries no key sequence. Killing a terminal's remote
tmux session is not among them and has no key sequence either: it happens only
as part of a terminal pane's own confirmed close, or as part of a confirmed
deletion of the Dev Session or group that owns the pane (§4.4).

Originally suggested defaults, and how they were reconciled:

| Suggested | Status |
|---|---|
| `Ctrl+K` Command palette | Superseded by `Ctrl+Shift+P` (`activationSequence` in `src/qml/CommandPalette.qml`). `Ctrl+K` is not bound at all. |
| `Ctrl+P` Switch Dev Session | Not implemented — there is no session switcher. |
| `Ctrl+Shift+T` New terminal | Not implemented as a key sequence; a new terminal pane comes from the palette's "Split Terminal Pane Horizontally/Vertically". |
| `Ctrl+Shift+V` New viewer | Not implemented as a key sequence, and it will not be: inside a terminal pane `Ctrl+Shift+V` is paste (§5.7). A new viewer pane comes from the palette's "Split Viewer Pane Horizontally/Vertically". |
| `Ctrl+S` Save active remote file | Implemented, in the viewer pane's text-editor handler (§8.1). |
| `Ctrl+W` Close active pane | Not implemented as a key sequence; "Close Focused Viewer/Terminal Pane" are palette commands. Note `Ctrl+Shift+W` is **not** this — it closes the whole window. |
| `Ctrl+Tab` Next pane | Not implemented. Pane focus is click-based today, so a "focus next pane" command would first have to be able to move focus (see `docs/PLAN.md`). |
| `Alt+1..9` Select Dev Session | Not implemented. |

Split shortcuts should be configurable because terminal applications and tmux may use overlapping combinations.

---

## 16. MVP Plan

### Phase 0 — Terminal Vertical Slice

- Qt window;
- one xterm.js terminal;
- Qt WebChannel bridge;
- SSH PTY;
- remote tmux attach;
- input and output;
- terminal resize;
- reconnect.

### Phase 1 — Core Workspace

- fixed three-region layout;
- session groups;
- Dev Session creation and switching;
- multiple viewer panes;
- multiple terminal panes;
- recursive splits within each region;
- server-side SQLite state;
- one SSH server;
- background terminal connections;
- session status aggregation.

### Phase 2 — Remote Viewers

- arbitrary HTTP and HTTPS websites;
- persistent external browser profile;
- remote `file://`;
- remote text and source viewer;
- Markdown viewer;
- image viewer;
- PDF viewer;
- directory browser;
- secure separation between external and internal pages.

### Phase 3 — Remote Editing

- Monaco editor;
- remote reads and writes;
- revision tokens;
- atomic save;
- conflict detection;
- remote file watching;
- unsaved recovery;
- Markdown edit and preview mode.

### Phase 4 — Agent Awareness

- `codeharbor-bridge`;
- Oh My Pi adapter;
- running, idle, waiting, error states;
- unseen completion badges;
- desktop notifications;
- Pi adapter;
- Claude Code hook adapter.

Because Oh My Pi is the primary daily driver, its adapter may be included in the first personally usable release.

---

## 17. Deferred Features

- general-purpose plugin marketplace;
- native binary plugins;
- multi-server workspaces;
- remote Chromium;
- collaborative multi-user editing;
- terminal transcript indexing;
- full three-way merge;
- language-server integration;
- debugger integration;
- Git GUI;
- remote process manager;
- multi-window layouts;
- workspace synchronization between different servers.

---

## 18. Fixed Product Decisions

- The application is named **CodeHarbor**.
- The UI is built in Qt Quick and QML.
- The core backend is C++ and is shared by the desktop and mobile clients.
- The desktop outer layout has exactly three fixed regions; mobile shows one selected pane.
- Viewer and terminal regions use independent recursive split trees; mobile reads their leaves as a pane list.
- Desktop terminals use xterm.js; mobile terminals use the in-process `src/vt` emulator.
- Terminals connect only to the remote SSH server.
- tmux provides process persistence.
- One SSH server is sufficient for version 1.
- Multiple terminal channels share one SSH connection.
- A Dev Session normally maps to one repository or project.
- A Dev Session may instead represent a specific task.
- Hidden terminal controllers remain connected where practical.
- Hidden terminal renderers may be suspended.
- Arbitrary websites are permitted.
- External websites receive no privileged bridge.
- `file://` always refers to a remote server file.
- Relative file paths resolve against the Dev Session repository root.
- Remote file editing and saving are first-class features.
- Conflicting saves never silently overwrite server changes.
- Workspace state is authoritative on the server.
- Unsaved recovery data is stored on the server.
- The client machine is never treated as a development host.
- Initial extensibility uses a viewer-handler registry, not a full plugin system.
- Oh My Pi is the highest-priority agent integration.

---

## 19. Product Definition

CodeHarbor is a purpose-built remote development command center for switching between persistent repository- and task-oriented workspaces.

It is not primarily a local IDE, terminal emulator, browser, remote desktop client, or tmux frontend.
That statement is about the product as a whole. It is not a statement about the viewer pane, which **is**
a web browser (§3.3) and is specified as one.

It combines those elements into one remote-first workspace where projects, files, processes, and session state remain safely docked on the server while the user connects from any supported client platform.
