# ACP v2: what changes for ImCode

Research notes, 2026-12-02. Sources: the v2 migration and initialization pages on agentclientprotocol.com, the "ACP v2 is available in Preview" announcement (2026-11-20), `schema/v2/meta.json` from the protocol repo, and the published npm packages of the agents. v2 is in **Preview**: "ready to build on", not frozen, no stable date. Steering and queueing are explicitly not defined yet ("coming").

## 1. What changes

Methods (from `schema/v2/meta.json`):

| v1 | v2 |
|---|---|
| `authenticate` | `auth/login` (same `methodId`); new `auth/logout`, required when `authMethods` is non-empty |
| `session/load` | removed: `session/resume` with `replayFrom: {type: "start"}`; the replay ends with a `replay_complete` update |
| `session/resume` | `replayFrom` optional (omit = reattach without replay); the agent sends a `state_update` before answering |
| `session/set_mode`, `current_mode_update`, `modes` | removed: a config option with `category: "mode"` |
| `session/set_config_option` | params `configId`, `type` (`id` or `boolean`), `value`; returns the full `configOptions` |
| `session/new` | `mcpServers` optional; the response has no `modes`, and does carry `configOptions` and `availableCommands` |
| `session/prompt` | response is `{messageId}`; optional `idempotencyKey`. The turn's end is a `state_update` (`idle` + `stopReason`), not the response. An error response means the prompt was not inserted |
| `session/cancel` | still a notification; completion is an `idle` `state_update` with `stopReason: "cancelled"` |
| `session/list`, `session/close` | baseline (required), no capability flag |
| `fs/*`, `terminal/*` (client side) | removed, along with the client `fs`/`terminal` capabilities |
| new | `tool_call/cancel`, `terminal/cancel` (client → agent, per item that advertises `capabilities.cancel`) |
| `session/request_permission` | `title` required, `description` optional, `subject` is a tagged union (`tool_call` with a ToolCallUpdate, or `command` with `command` + `cwd`); `options` has at least one entry. The agent withdraws a pending request with `$/cancel_request` |
| `elicitation/create` | exactly one of `sessionId`/`requestId`; `pattern` dropped from string fields |

`session/update` variants:

- `user_message_chunk` / `agent_message_chunk` / `agent_thought_chunk` stay, but `messageId` is now required. New whole-message upserts: `user_message`, `agent_message`, `agent_thought`.
- `tool_call` is removed: the first `tool_call_update` for an id creates the call. New statuses `cancelled` and `paused`. New `tool_call_content_chunk` appends one content item.
- `diff` content: `path`/`oldText`/`newText` are replaced by `changes[]` (add/delete/modify/move/copy) plus an optional `patch` (`git_patch`).
- `terminal` content is a reference only (`terminalId`); the data comes in the new `terminal_update` and `terminal_output_chunk` (base64).
- `plan` becomes `plan_update` (`planId`, `items` or `markdown`); new `plan_removed`.
- `available_commands_update`: each entry has `type: "command"` and its input has `type: "text"`; a notification replaces the whole list.
- `config_option_update`: `id` → `configId`, `group` → `groupId`.
- New `state_update` (`running` / `idle` / `requires_action` / `unknown`, optional `stopReason`, `error`, `background`) and `replay_complete`.
- `session_info_update`, `usage_update`, `subagent_update`, notices and compaction are kept. Top-level `_meta` is now a patch.

MCP servers need `type` (`stdio` or `http`; `sse` is gone), stdio `command` must be absolute, and names must be unique.

Capability negotiation (`initialize`):

- The request carries `protocolVersion`, `info` (required, replacing `clientInfo`) and `capabilities` (replacing `clientCapabilities`). The response carries `protocolVersion`, `info`, `capabilities` and `authMethods`.
- Markers are objects: `{}` means supported, while omitted or `null` means unsupported. There are no booleans.
- Agent: `capabilities.session` (`{}` = the baseline set above), `session.prompt.{image,audio,embeddedContext}`, `session.mcp.{stdio,http}`, `session.delete`, `session.additionalDirectories` and `session.systemPrompt`. `loadSession` and `sessionCapabilities.resume/list` are gone because they are now baseline.
- Client: `auth.terminal` and `elicitation.{form,url}`. There is nothing else, since `fs` and `terminal` are removed.

## 2. Coexistence and what the agents speak

- One connection speaks exactly one version. The client sends the highest version it supports, and the agent answers with the highest version ≤ that, or `-32022` with `data.supported`. A v1-only agent answers a v2 `initialize` with `protocolVersion: 1`. The client may repeat `initialize` with a lower version before any other request, or reconnect.
- Pitfall: when a v1 agent reads a v2 request, it finds no `clientCapabilities`, so it loses `auth.terminal`. Claude then offers no sign-in method. For v1 agents, reconnect (or re-`initialize`) with a v1-shaped request; don't stay on the downgraded v2 request.
- The official SDKs pick a version per connection (`agentProtocolRouter().withV1().withV2()` in TS, `protocol_router()` in Rust) and don't translate between versions. v2 is meant to be additive, so the guidance is to keep the v1 handlers.

Agents, checked against the published packages today:

| Agent | Version | Speaks |
|---|---|---|
| claude-agent-acp | 0.114.0 | **v1 and v2** (router, `CLAUDE_AGENT_ACP_PROTOCOL=auto\|v1\|v2`, default auto). v1 keeps `_session/steering`; v2 has no steering method: a `session/prompt` during active work is pushed into the running turn with a steering priority |
| codex-acp | 2.12.1 | **v1 and v2** (router, `withV1(...).withV2(v2Agent)`) |
| gemini-cli `--acp` | 0.72.0 | v1 only (`PROTOCOL_VERSION = 1`, no router) |
| grok | 1.0.98 | unknown: the npm package is a bootstrap that downloads a binary; not checked |
| cursor-agent | registry binary | unknown; not checked |

So we stay mixed for a long time: ImCode needs both versions, chosen per connection.

## 3. What our code needs

acpp (`types.hpp` is 795 lines; `connection.cpp`, `agent.cpp`):

- Add a v2 type set next to v1 (`acp::v2::` or versioned structs), with `kProtocolVersion` becoming a supported range. The bulk of it: initialize, capability objects, the permission request with `subject`, `state_update`, `tool_call_update` + content chunk, the new diff, `plan_update`, the terminal updates, the message upserts and `replay_complete`. **Roughly 600–900 lines plus round-trip tests.**
- `ClientConnection`: send v2 `initialize`; on a `protocolVersion: 1` answer, re-`initialize` with the v1 shape; route methods by the negotiated version (`authenticate`/`auth/login`, `session/load`/`resume+replayFrom`, `set_mode` gone). Small, ~150 lines.
- Agent role: a v2 `Agent` interface is only needed if something serves v2 (the tests' in-process agent). This can wait; do client-only first.

acp-host (`client.cpp`, 612 lines). Keep `AcpEvent` as the contract with the core, so `src/thread.cpp` changes little. **Roughly 250–400 lines.**

- **Turn end.** `prompt()` sets `turnActive_` false and emits `TurnEnded` from the prompt response. In v2 that response arrives at insertion, so `TurnEnded` has to come from `state_update idle` (`stopReason`, or `error` → `Error`). `turnActive_` should follow `running`/`requires_action`. This is the riskiest change: the UI's idle/busy state rides on it.
- **session/load replay.** `openSession()` maps to `resume` + `replayFrom:start`. `replay_complete` gives an exact end of the history, which v1 never had. `ResumeFailed` must handle the new `-32002` (deleted) and `-32602` (bad cursor) errors.
- **Steering.** v1 uses `_session/steering` with the `_meta.steering` flag from `initialize`. In v2 (claude, the only agent that steers today) steering is just `session/prompt` during a turn: `steer()` sends a prompt, `prompt()` must stop refusing while `turnActive_`, and `SteerResult` needs a new meaning (there is no `outcome`; success = a `messageId`). Since the spec says steering vs queueing is "up to the Agent" for now, the UI can't promise which one happens.
- **Permissions.** `requestPermission` reads `req.toolCall.title`; in v2 it should use `title`/`description` and show the `command` subject (command + cwd). Also handle `$/cancel_request` for a pending prompt (remove the card), which v1 never sent.
- **Terminal auth.** `auth/login` replaces `authenticate`; `caps.authTerminal` becomes `capabilities.auth.terminal: {}`. The terminal method's `args`/`env` are unchanged as far as the migration page says. The v1 fallback must resend v1 capabilities (see §2), or Claude sign-in breaks.
- **Config options / model picker.** `id`→`configId` and `group`→`groupId` in `configOptionsFromJson`; `set_config_option` gains `type`; modes arrive as a `category: "mode"` option (we already ignore `current_mode_update`, so nothing is lost). Boolean options become possible.
- **Tool calls.** Create on the first `tool_call_update` (the UI already upserts by id, so mapping it to `ToolCall` on first sight is enough). Map `paused`/`cancelled` statuses. Rebuild `ToolDiff` from `changes[]` (modify → old/new text, or show `patch`). Fold `tool_call_content_chunk` into the content text.
- **Plan.** `plan_update` items → today's `Plan` event; `markdown` plans need a text fallback.
- **Messages.** Chunks are unchanged apart from `messageId`. Whole-message `agent_message` upserts need a "replace" path in the thread (today it only appends deltas). An agent could send only upserts, so this is required for v2.
- **Commands.** `type` fields are additive, so the existing parser probably works as is; verify.
- **MCP config.** Add `type: "http"` to the server entry, and gate it on `capabilities.session.mcp.http`.

## 4. Suggested order

1. acpp: v2 types and round-trip tests against `schema/v2/schema.json` fixtures. No behaviour change.
2. acpp: version negotiation in `ClientConnection` (offer 2, fall back to a v1 re-`initialize`), plus an in-process test against a v1-only agent. Ship it with v2 behind a switch (env/setting), default v1.
3. acp-host: a v2 translation layer into the same `AcpEvent`s (turn state, resume/replay, permissions, auth, config options, tool calls, plan, message upserts). The core and UI stay on `AcpEvent`.
4. Test against claude-agent-acp and codex-acp (both serve v2) with the switch on; force `CLAUDE_AGENT_ACP_PROTOCOL=v1` to test the fallback path. Gemini covers v1-only.
5. v2 steering (prompt-during-turn) and the `$/cancel_request` permission withdrawal: these need UI wording changes and are the parts the spec says are still moving.
6. Default to offering v2 once Preview → stable, or once the remaining agents say what they speak.

Not checked: grok and cursor-agent binaries; the per-topic v2 pages (tool-calls, auth, config options) beyond the migration page; the tail of the migration page (agent and SDK checklists), which was read only in summary.
