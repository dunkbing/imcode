# Core: a background server for threads

Status: steps 1 to 3 are built, and the window attaches to a core (step 4) on macOS and Linux: by default, unless **Keep working in the background** is off; on Windows the core is built and tested headless (a Windows Server test host: the server test, the lock and agent turns), and its notification-area item is built but not yet seen on a real desktop; where no core can run (iOS) the threads run in the window as before. The phone and the Linux tray are not built, a Windows window does not put cores on other machines, and nothing here is released.

## Why

Today the agents are children of the window process.
Closing the app (or the phone suspending it) ends them, or at best keeps the process alive in the tray.
A phone cannot start agent processes at all, and a remote host is only reached through one ssh connection per operation.

The goal: closing every window leaves the threads running, and opening a window shows the live state at once.
A connecting step appears only when the server itself is stopped.

## Shape

ImCode is not a terminal tool.
Its unit is a **thread**: one agent in one folder (here or on another machine), with a transcript of structured items (messages, thoughts, tool calls with diffs, plans, permission and sign-in prompts), a queue of messages, and the agent's own options (model, mode, effort).
Around the threads sit projects (folders), machines (ssh hosts), the files and changes of a thread's folder, and a terminal panel.
So nothing here streams screen bytes: clients receive items and records, and the one byte stream in the product, the terminal panel, stays in the client until a later phase.

```
window / phone / script  --attach-->  core  --stdio-->  agent (ACP)
  (draws, holds focus)             (owns threads)     (one per thread)
```

- **core**: `imcode --core`, the same binary with no window.
  It owns the agent processes, the threads and their transcripts, the permission prompts, the queue of messages, the machines and their ssh links, the project list, and `state.json`.
- **client**: anything that draws: the desktop window, the phone, a script.
  A client keeps only what is its own: window size, panel widths, theme, focus, scroll, the open file, a draft being typed.
- One core per machine and user.
  A remote host runs its own core, and the local client reaches it through the transport below.
- The default stays a single process: the window and the core in one, as today.
  The core is the same code behind the same API either way, so the window can drive an in-process core with plain calls and a remote core over the socket.

If a feature only makes sense with a window to return to, it stays in the client.

## Trying it

```sh
imcode --core &                      # a core for the data folder (IMCODE_DATA_DIR or the default)
( printf '%s\n' '{"jsonrpc":"2.0","id":1,"method":"subscribe","params":{}}'; sleep 5 ) | imcode --connect
```

The core takes `core.lock` in the data folder (a second one exits quietly), loads `state.json`, and binds `core.sock` last.
A window attaches to the core of its data folder and starts one when none runs (a detached `imcode --core`, log in `core.log`); with the setting off, or in headless checks, the window runs its threads itself and must not share the folder with a core, since both would write `state.json`.
`IMCODE_ATTACH=1` or `0` forces either.
A thread's transcript is not loaded until a client calls `thread.open`, since the agent holds it and replays it on `session/load`.
`imcode --connect` relays stdin and stdout to the socket, so `ssh host imcode --connect` reaches a remote core.

## Quitting and stopping

Quitting the window leaves the core running, with its agents, local or on a remote host.
Opening the window again attaches to it at once.
Stopping the background is a separate, explicit action:

- **macOS:** with no window attached, the core has its own Dock tile, and its menu reads **Running in Background**, **Open ImCode** and **Stop Running in Background** (it asks first while turns are running, saying how many); clicking the tile opens the window.
  With a window attached the core has no tile, so there is one icon.
  The window's tray menu (when the tray option is on) and Settings have **Close Background**, which stops the core and quits the window too.
- **Linux and Windows:** the tray menu has the same item.
- **Anywhere:** `imcode --stop` asks the core to save and exit (`server.stop`), and returns when it is gone.
- A remote core is stopped the same way, through its connection, from the machine's menu in the window.
- Stopping asks for no confirmation unless a turn is running, then it says how many (the Dock and tray items; `--stop` does not ask).
- Logging out or shutting down ends the core like any other process, and the next start restores the threads from the saved state.
- A setting, **Keep working in the background** (Settings, on by default, kept per device in `settings.json`), turns this off: the window runs its threads itself and quitting stops them, as before. It takes effect the next time ImCode opens.
  It is separate from the tray option, which only decides whether closing the window hides it.

## Phases

Order matters: the core is built as a second consumer of `Thread` first, and the window moves onto it only once it is proven.
The window reads `Thread` fields directly in many places (`items`, `Item&` in the thread view and main), so switching it is a separate, large step.

1. **Pure parts.**
   The wire form of an item, the per-thread event log and the client mirror, with unit tests.
2. **A core object around the existing threads.**
   It polls them, turns changes into events by diffing the transcript after each poll, and offers the calls below, tested in process.
3. **`imcode --core` and `--connect`.**
   A process with no window: the lock, the socket, the loop.
   The window does not start a core yet, so two writers never share `state.json`.
4. **The window as a client.**
   It attaches to a core instead of owning threads; closing it leaves the threads running.
5. **Remote core.**
   The app installs the same binary on a host (as it already does for the helper), and the client talks to it over the existing ssh connection.
   This closes the roadmap item for runs that survive a disconnect.
6. **Phone and others.**
   The phone attaches to a core reachable over ssh, a LAN or a tailnet.
   Files, changes and the terminal go through the core as calls and one byte channel.

Each step ships on its own.

## Transport

- **Local**: a Unix socket in a directory only the user can enter (mode 0700); on Windows also a Unix socket (afunix, Windows 10 and newer) in the data folder, which only that user can read.
  There is no password: whoever can connect is the user, as with a shell.
- **Remote**: `imcode --connect` on the host speaks the protocol on stdin and stdout, and the client runs it through the built-in ssh.
  It adds no encryption or login of its own: ssh does both.
  The same command works through any other pipe that carries bytes unchanged.
- **LAN or tailnet**: a listener is a later step and needs a pairing code, since the socket's permissions no longer protect it.
- A core is never exposed on a public port.

## Protocol

JSON-RPC 2.0, one message per line.
Every client, whatever its language, can use it with a pipe and nothing else.

### Handshake

`hello` sends the client's protocol generation and the features it understands.
The reply carries the core's generation, version and features.
A feature is used only when both sides list it.
A client older than the core keeps working, since the API only grows.

### Attach

`subscribe` returns a snapshot and a sequence number, and then events follow as notifications:

```
{"method":"event","params":{"seq":42,"thread":"t7","type":"item","data":{...}}}
{"method":"heartbeat","params":{"seq":42}}
{"method":"missed","params":{"seq":57}}
```

- The snapshot holds every thread's record and the tail of its transcript.
  Older transcript pages are fetched on demand when the client scrolls up.
  Opening is therefore the cost of one snapshot, never a replay.
- `seq` rises by one per event.
  The core sends a heartbeat when it has nothing to say, so a client can tell a quiet core from a dead link.
- A client that falls behind gets `missed` and takes a fresh snapshot, dropping events whose `seq` is not above it.
  `seq` restarts with each core process, so a client also takes a fresh snapshot after reconnecting.
- Subscribe first, then read anything else, so no change slips between the two.

### Events

| type | data | apply |
|---|---|---|
| `created` | the whole thread record | add it |
| `removed` | `{}` | drop it |
| `item` | an appended or replaced transcript item, with its index | set it at the index |
| `status` | `{state, turn}`: running, idle, waiting for a permission, signing in, lost | replace |
| `config` | the agent's model, mode and effort options | replace |
| `title`, `usage`, `queue` | the new value | replace |
| `lost` / `restarted` | the reason, then the new record | see recovery |

Streaming text arrives as `item` events that replace the last item, coalesced to at most one per frame interval, so a slow link never queues a backlog.

### Calls

One method table is the single source of truth: the client calls and the tests use it (a plain table in the code, no generator), and the schema of each release is kept.
Examples: `thread.create`, `thread.send`, `thread.interrupt`, `thread.setOption`, `permission.answer`, `thread.archive`, `thread.history {before}`, `files.read`, `files.list`, `git.status`.
Errors carry a stable `kind` and a hint, so a client can react without parsing text.

For a client that embeds agents in its own app (DearSQL's assistant):
- `thread.create` takes `meta` (any JSON, kept with the thread and saved, returned in its record, never read by the core) and `mcp` (`{url, name, token}`: an HTTP MCP server offered to the agent when its session starts, on this machine only).
- `thread.setMeta {meta}` replaces the meta. `thread.setMcp {url, name, token}` replaces the server and answers `{applied}`: an idle agent started with the old one is stopped (the transcript stays; the next message starts the agent again and resumes the session). `applied: false` means a turn or a question still holds the old one; call again once the thread is idle.
- Thread ids (`t1`, `t2`, ...) are numbered per core process and change when it restarts. A client keys its own records by something it puts in `meta`.
- The MCP token is never saved or sent back: a record shows only `mcp: true|false`, and a client sends the server again after the core restarts (a new `instance` in `subscribe`).
- `thread.send` takes `blocks` besides `text` and `files`: ACP content blocks sent after them as they are (a table's DDL as a `resource`). A message with blocks is queued like any other but not steered into a running turn.

The schema of the last release is kept in the repository, and a test fails on any change that would break an older client: a removed method or field, a new required input, an input that accepts less.
A real break needs a new generation, chosen on purpose.

### Shared documents

`doc.get {name}` and `doc.set {name, value, version}` store opaque JSON per name, written only when the version matches (a stale write fails with `conflict`).
They hold what several screens of one user should share but the core need not understand, such as the order of open tabs.
Change events carry the name and version, not the value; a client re-reads.
Focus, scroll and draft text are not documents, they stay in each client.

## What the core owns

| Core | Client |
|---|---|
| agent processes and their stdio | rendering, fonts, theme, panel sizes |
| threads, transcripts, queued messages, options | window size and place, focus, scroll |
| permission and sign-in prompts waiting for an answer | the draft being typed, which thread is open here |
| the project list, the machines and their ssh links | the sidebar's filter and the open file |
| files and git of a thread's folder: tree, file reads, changes, worktrees | notifications shown to this user |
| a thread's turn changes (folder trees before and after) | the terminal panel (until the later phase) |
| a transcript another client (the agent's own cli) is writing: followed and shown | |
| earlier conversations found in the agent's history, offered once per machine | |
| `state.json`, written by the core only | |

Saved data is two files in the data folder. `state.json`, written by the core only: `agents`, `machines`, `projects`, `threads` (`title`, `session`, `pinned`, `archived`, `updated`, ...), `defaults`, `options`, `importAsked`. `settings.json`, written by the window of each device: `theme`, `window`, `layout` (panel sizes), `sidebarHidden`, `filter`/`filters`, `last` (the open thread), `machine`, `lastAgent`, the notify toggles, `keepRunning`, `onboarded`, since a phone and a desktop want different ones.

Every thread has exactly one owner, its core.
A second screen sees the same transcript, and either can answer a prompt: the first answer wins, the other sees it resolved.

## Recovery

- **Window closed or phone suspended**: nothing happens to the core.
  The next attach is a snapshot.
- **Link dropped** (ssh, sleep, wake): the client keeps its last state, shows the link as reconnecting, retries, and on success subscribes again and takes a snapshot.
  Other hosts are independent.
- **Agent process died**: the thread is marked `lost` with the reason.
  The core starts the agent again and resumes the session with `session/load`, then sends `restarted`.
  Sends return `unavailable` meanwhile, and the client retries after `restarted`.
  Repeated failures back off, 1.5 s doubling to 60 s.
  The turn that was running is not resumed, and the transcript says so.
- **Core restarted on purpose** (an update): agents are children of the core, so they end with it.
  The core saves the threads first; on start it brings each one back as above.
  A restart costs a running turn, never a thread.
  Updates are the most common cause of loss in similar systems, so the client warns before restarting and the transcript says exactly which turns were cut.
  A holder process that keeps agents alive cannot be done by handing over a pipe to a new process the way a terminal can be handed over, so a holder would have to be an agent-side proxy; that is deferred, and `session/load` is the supported path.
- **Saved state** is written by one writer thread that keeps only the latest copy, to a temporary file, synced and renamed, never on the thread that holds the state.
  A corrupt file is never silently reset: it is moved aside as `.bad` and the core starts with what it can read, saying so.
  A copied disk (a new machine identity) forgets live agents and starts from the saved threads.
- **Core crashed**: the same as an update, and the next start reads the last saved `state.json`.
- **Machine rebooted**: the same, once the core is started again (a launch agent or a user service, set up from Settings).

## Starting, locking and versions

- **One core per data directory.**
  The core takes an exclusive file lock (`core.lock`) for its whole life; the OS drops it on a crash, so there is no pid file to go stale.
  A second `imcode --core` that loses the lock exits quietly with success, so stopping a core never makes something respawn it.
  The winner writes its socket path into the lock file, so a client with a different environment can say where the core really listens.
- **Starting.**
  A client connects; if that fails it waits on the lock, and only when it can take the lock itself (the old core is fully gone) does it start a core.
  A refused connection alone is never a reason to start one: a core that is busy or still starting would be shadowed by a second.
  The core binds its socket last, after it has loaded `state.json` and is ready, so no client sees a half-started core.
  Allow a slow start (15 s) before reporting failure.
- **Never unlink a live socket.**
  Before binding, try to connect; if something answers, exit.
- **Tell the failures apart.**
  "No core installed", "core installed but unreachable", "core too old" and "app too old" are four different screens with four different fixes.
- **Versions.**
  `hello` carries a protocol range (min and max) and the feature list, not one integer that must match.
  A client picks the highest generation both support.
  Only when the ranges do not overlap does the client show an update screen, and it names which side to update.
  The check runs on every reconnect, not only at the first connect, since a core may have been updated meanwhile.
- **Updating the core** is replacing the binary beside the old one, checking `--version`, then restarting it.
  A client is told before a restart that running turns will end, with the count.
  A core installed by a package manager is not updated in place.

## Resume instead of resnapshot

A snapshot on every reconnect is simple but costly for a phone on a flaky link or a core with many threads.
So each thread keeps its own append-only event log with its own sequence, and the core also keeps a bounded ring of recent events per thread.

- A client remembers the last sequence it applied for each thread and asks `subscribe {resume: {thread: seq}}`.
- If the core still holds those events it sends only the missing ones, otherwise a snapshot of that thread alone, never of every thread.
- The ring is in memory, since the agent holds the transcript and replays it, so a resume is valid only for the same core instance (an id sent in the subscribe reply); a restarted core makes every client take a snapshot of the threads it watches.
- A calm client costs the core nothing: no snapshot is built for a subscriber that is up to date.
- Events carry the thread id, so a client that watches one thread asks for one thread's events and nothing else.

## Backpressure

- Each client has a bounded send queue per thread.
  When it overflows, the queue is dropped and replaced by a resume point, so memory per client stays flat however slow the client is.
- A client that has not read for a set time is disconnected; it comes back through resume.
- A heartbeat only when nothing else is queued, so a quiet link is distinguishable from a dead one.
- The control channel (calls and answers) has its own small cap, so a stalled event stream never blocks an answer to a permission prompt.
- Snapshots and logs are built outside the state lock, and disk writes happen off it, so a save never stops every thread.

## Mutations, retries and screens

A dropped link loses calls in flight, and the client will retry, so a retry must not double-act.

- Every mutating call carries a client-chosen request id; the core remembers recent ids per client and answers a repeat with the first result.
- A permission answer names the thread, the turn and the prompt it answers.
  If the turn was restarted or the prompt was already answered, the call fails with `stale` instead of answering something the user never saw.
  The same precondition applies to `thread.send` when the client asserts the turn it saw.
- Shared structure (tabs, order) is one document per concern, not one blob per host, so two screens editing different things never conflict; a real conflict keeps both edits where it can and tells the user.
- Pane and layout sizes belong to the client; the core never takes a size from a client, so a phone cannot change what the desktop shows.
- Every client shows which core it is attached to (its name, and the host for a remote one), so two screens can never silently show different machines.

## Reconnecting

- The client keeps its last state while the link is down and shows the link's own status in one place: connecting, connected, lost, needs sign-in, needs update.
  Per-thread flags are derived from it, not set by hand.
- Retry with backoff: 250 ms doubling to 30 s for a dropped link.
  A failed ssh login backs off much more slowly (2, 5, then 10 minutes), since repeated failures can lock the user out; it is retried at once on wake and on a manual retry.
- Probes never run on the UI thread, and one unreachable host never delays another.
- Machine state is pushed as events like everything else, not polled.
- Reconnecting redials the same core; it never starts a new one.
- Silence for the heartbeat interval plus a margin gives up the link, and the ssh child is killed, not waited for.
- After a wake the link is checked at once instead of waiting for its timeout; right after wake the network and the ssh agent may not be ready, so the first failure is retried quickly once before the slow backoff applies.

## Environment

A core started once lives for days, so its own environment goes stale: the ssh-agent socket, a display, `PATH`, `TERM`.

- The client sends the current values of `PATH`, `HOME`, the ssh-agent socket and the proxy variables with each `thread.create` and each restart of an agent, and the core spawns the agent with those, not with its own birth environment.
- `TERM` is never inherited from whatever started the core.
- On a remote host the agent starts under the login shell's `PATH`, as it does now.
- A core started from a service gets a fresh login environment, not that of a shell that happened to start it.
- `IMCODE_DATA_DIR` is the core's data folder. `IMCODE_AGENTS_DIR` overrides where agent downloads (the managed Bun, registry binaries) go, which is `<data>/agents` by default; another app's core keeps its own there (DearSQL: `~/.dearsql/agents`).
- An agent that ships as a binary in the ACP registry (Cursor, Antigravity) and is not on `PATH` is downloaded on its first start, once per thread start; a failure shows as an error item.

## Platform notes

- **macOS:** the core must run apart from the window process and under its own app identity (a signed helper or a login item), or quitting the window ends the agents, and the OS ties network and file permission prompts to the wrong app.
  It starts at login through launchd.
- **Linux:** a user service; on a remote host the login session ending stops processes unless lingering is on, so the app checks for it and shows the one command that fixes it.
- **Windows:** `imcode.exe --core` (or `imcode-core.exe`) runs the server on a thread and a notification-area item on the main one. Unix sockets (afunix), `select` for the wait, `LockFileEx` one byte past the text for the folder and session locks (so the socket path stays readable while held), and `CreateProcess` detached, outside its parent job, with only the log handle inherited. Agents start with no console window. Not done: started at login, the `--connect` relay (it is for remote hosts), and cores put on other machines from a Windows window.
- Raise the open-file limit at start (macOS defaults to 256), and reap child processes, so many threads never exhaust descriptors or leave zombies.
- Avoid idle wakeups: a core with nothing running does no periodic work other than the heartbeat.
- A full disk must not kill the writer: report it, keep serving, retry.

## Per-screen rules

- A second client is an equal: it can send, interrupt and answer.
- A mutation made by one screen reaches every other as an event, never as a poll.
- Notifications are decided by the core (a thread needs an answer, a turn finished) and delivered by the client that is in use; when no client is attached, none is shown, and the next attach shows what was missed.
- A client that cannot draw (a script) can use the same calls, which makes headless tests of the UI-free logic cheap.

## Security

- The core runs agents with the user's access.
  It is not a sandbox, and the permission prompts are the agent's own, passed through.
- Anyone who can connect to the socket can do what the user can.
  Keep the directory at 0700, never forward the raw socket to anyone you would not give a shell.
- Over ssh, the login and host keys are ssh's.
  A custom transport must supply its own trust.
- Credentials (agent sign-ins, ssh passwords) stay where they are today and never pass through the protocol or the event stream.
- Two cores that are added to each other can run commands on each other: a client for a phone should get a narrower scope (read, answer prompts, send messages, no file writes or new threads) once there is a way to pair it, and the pairing code gates the LAN listener.

## Tests

- Unit tests on the pure parts: sequence numbering and `missed`, snapshot plus event apply, the compatibility check against the last released schema.
- Headless checks drive a client against an in-process core, then against a core in a second process through the socket, with the same scenarios.
- A reconnect test kills the link mid-stream and checks that no event is lost or applied twice.
- Agent runs for tests use the real `HOME`, a throwaway folder and a throwaway data directory, as the existing agent tests do.

## Open questions

- How large a first snapshot a phone on a slow link can afford: page the transcript by item count or by bytes.
- Whether `state.json` stays the store (one writer, the core) or the per-thread event logs become the store and `state.json` an index.
- How long the per-thread log and ring are kept, and how a transcript past the ring is paged.
- How a client chooses between several routes to one host (LAN, tailnet, ssh).
- The exact pairing flow and scopes for a phone.
- Whether a restart can ever keep an ACP agent alive without a proxy; until then restarts cost the running turn.
