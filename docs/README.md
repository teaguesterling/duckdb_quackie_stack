# quackie_stack

quackie_stack is a DuckDB extension that reads agent session logs with SQL.
It reads Claude Code, Codex CLI, pi (pi-coding-agent) and agy (Antigravity CLI) logs: one JSON object per
line, in `.jsonl` files. One query can read files of all four runtimes (see "Runtimes").
It also reads opencode, which keeps its sessions in one sqlite database: see "opencode".
Each function is a table macro that takes a path or a glob.

The extension gives each log file four views:

- **events**: one row per message part, in order, with turns and tool calls.
- **blocks**: the conversation as `duck_blocks`, for the markdown and duck_block_utils extensions.
- **sessions**: one row per session or sub-agent.
- **records**: every line of every file, verbatim, so you can rebuild each file byte for byte.

## Build and load

The extension is not yet in a DuckDB repository. Build it from source against DuckDB v2.0.1:

```sh
git clone --recurse-submodules <this repository>
make release
./build/release/duckdb -unsigned
```

Then load the built file:

```sql
LOAD 'build/release/extension/quackie_stack/quackie_stack.duckdb_extension';
```

The functions use the `json` extension. `read_session` also needs two community extensions:

```sql
INSTALL markdown FROM community;
LOAD markdown;
INSTALL duck_block_utils FROM community;
LOAD duck_block_utils;
```

The examples below use the synthetic logs in `test/data/claude/`.

## Recipes

Short, tested tasks with their input and output:

- [Find your expensive or failed agent sessions](recipes/find-expensive-or-failed-sessions.md)
- [Pull every command that an agent ran](recipes/list-the-commands-an-agent-ran.md)

## Functions

| Function | One row per | Needs |
|---|---|---|
| `read_session_events` | message part (an event) | json |
| `read_session` | duck_block | json, markdown, duck_block_utils |
| `read_session_list` | session or sub-agent | json |
| `read_session_pending` | tool call with no result yet | json |
| `read_session_card` | top-level session, with counts from its events | json |
| `read_session_records` | line of a file, verbatim | json |
| `read_session_lines` | line of a file, parsed | json |
| `read_session_ledger` | line of a file, with its disposition | json |

All functions take `subagents`; the default is `true`, except for `read_session_pending`. `true` also reads the sub-agent logs under
`<session>/subagents/`. A sub-agent's `session_id` is `<parent session>/<agent file name>`. `read_session_card` has no
`subagents` parameter: it always reads them (see `read_session_card`).

### read_session_events

One row per event: a user message, an agent message, a thinking part, a tool call, a tool result,
a harness error, a system prompt or a skill list. `turn` and `run` group the events.
`call_id` links a tool call to its result, and to a hook error on that call.

```sql
SELECT seq, actor, kind, tool, left(content, 30) AS content
FROM read_session_events('test/data/claude/proj/*.jsonl')
LIMIT 4;
```

```
seq  actor   kind           tool  content
1    system  system_prompt  NULL  You are a test agent.\nBe brief
2    system  skill_list     NULL  - alpha: does a\n- beta: does b
3    user    message        NULL  Please **list** files 🦆
4    agent   thinking       NULL  I will look.
```

Columns: `session_id, runtime, seq, doc_id, source_id, source_seq, source_part, source_offset,
parent_source_id, ts, turn, run, trigger, actor, kind, tool, call_id, format, content, data, model,
tokens_input, tokens_output, tokens_cache_read, tokens_cache_write, cof_doc_id, filename`.

`cof_doc_id` is the key of the search-index document that the event belongs to. It is not unique
per event: several events can share one key. The key is the session id, a colon and the byte offset
of the source line (`<session id>:758`), plus `#tu<i>` for a `tool_use` part or `#tr<i>` for a
`tool_result` part. `<i>` is the index of the part in the record's content list, from 0.

Two cases give several events one key:

- The sub-parts of one tool result. A result that holds text and an image gives two events, and
  both have the key `<session id>:3036#tr0`.
- The text parts of one record. Each text part of a user or agent record is one event, and all of
  them have the key `<session id>:<offset>`.

`cof_doc_id` is NULL for these events:

- every event from a side-chain record (`isSidechain` is true);
- every agent event from a record whose model is `<synthetic>`;
- a user text part when the record's text is empty, also in a compaction summary;
- a user text part when the record's text holds only injected blocks (`<system-reminder>`,
  `<cross-session-message>`, `<agent-message>`, `<task-notification>`), except in a compaction
  summary;
- an agent text part when the record's text is empty;
- a tool result whose text is empty, such as a result that holds only an image;
- a `server_tool_use` part (kind `tool_call`) and an `advisor_tool_result` part (kind
  `tool_result`): only `tool_use` and `tool_result` parts get a `#tu<i>` or `#tr<i>` key;
- every other event: thinking parts, images, queued input, harness errors, system prompts and
  skill lists.

Parameters: `runtime := 'auto'`. `'auto'` detects the runtime of each file (see "Runtimes").
`'claude-code'`, `'pi'`, `'codex'` and `'agy'` require that runtime: a file of another runtime gives an error.

### read_session

The conversation as `duck_blocks`: one document per log file, with turns and tool calls as sections.
It needs the markdown and duck_block_utils extensions (see "Build and load").

```sql
SELECT filename, count(*) AS blocks
FROM read_session('test/data/claude/proj/*.jsonl')
GROUP BY filename;
```

Columns: `kind, element_type, content, level, encoding, attributes, element_order, filename`.

Parameters:

- `parse_messages := ['user', 'agent']`: parse the markdown of these actors' messages into blocks.
  Use `['all']` for every actor.
- `filename := true`: include the `filename` column.
- `runtime := 'auto'`: as for `read_session_events`.

### read_session_list

One row per session or sub-agent, with its title, times and parent.

```sql
SELECT session_id, title, parent_session_id, agent_type
FROM read_session_list('test/data/claude/proj/**/*.jsonl');
```

```
session_id                                     title            parent_session_id                     agent_type
11111111-2222-3333-4444-555555555555           Fixture session  NULL                                  NULL
11111111-2222-3333-4444-555555555555/agent-a1  Count files      11111111-2222-3333-4444-555555555555  general-purpose
11111111-2222-3333-4444-555555555555/agent-a3  Nested check     11111111-2222-3333-4444-555555555555/agent-a1  general-purpose
```

Columns: `session_id, runtime, title, parent_session_id, parent_call_id, agent_type, started_at,
ended_at, cwd, git_branch, unknown_records, invalid_records, filename`.

### read_session_pending

`read_session_pending(path, runtime := 'auto', subagents := false)` gives one row per tool call with
no result yet. Columns: `session_id, runtime, call_id, tool, input, ts, turn, seq`.

A turn end after a call closes it, because a crashed call never gets a result. A turn end is a model
message with no tool call and:

- Claude Code: `stop_reason` is `end_turn`.
- Codex closes calls on an assistant message with `phase` set to `final_answer`.
- pi: `stopReason` is `stop`.
- agy: the step has content. agy writes no stop marker, so this is an inference.

In Claude Code logs, `server_tool_use` and the sidechain records of a main file are not counted.
A row does not say if the tool runs or waits for a permission. opencode is not covered.

### read_session_card

`read_session_card(path, runtime := 'auto')` gives one row per top-level session: what the log says about
its title, place, time, size, tokens, tools, files, commands, git, errors and ending, from one pass over its
events. It reads `subagents := true` always: a sub-agent is counted in its parent and has no row of its own.
A path, or a pattern with no `**` that ends in `.jsonl` (`projects/*/*.jsonl`), also reads the sub-agent logs
of its sessions, `<path without .jsonl>/subagents/*.jsonl`. A pattern with `**` must reach them itself.
The sidechain records of a main file (Claude Code) are not events here, as in `read_session_pending`.
A session id with a `/` is a sub-agent. Claude Code, Codex, pi and agy are covered; opencode is not.

```sql
SELECT session_id, end_state, turns_user, tool_errors, first_request
FROM read_session_card('test/data/card/claude/rich.jsonl');
```

```
session_id  end_state     turns_user  tool_errors  first_request
rich        waiting_user  1           1            build the thing please
```

| Group | Columns |
|---|---|
| Identity | `session_id, runtime, path` (the file) |
| Name | `title` (as `read_session_list`), `title_source` (`custom`, `agent_name`, `ai`, `session_info` or `description`), `first_request` (the first text part of the first user message, 200 characters at most). Both go through `quackie_stack_redact` (see below) |
| Place | `cwd`, `git_branch_first`, `git_branch_last` |
| Time | `started_at, ended_at, duration_ms`, `active_ms` (the sum of gaps between events that are under 5 minutes) |
| Size | `turns_user, turns_agent` (messages: a message with several parts counts once), `events` (parts), `compactions, subagents` |
| Tokens | `tokens_in, tokens_out, tokens_cache_read, tokens_cache_write` (the main file), `tokens_subagents` (input plus output), `models` |
| Tools | `tool_counts` (a map of tool name to calls), `tool_errors` (results with `is_error`) |
| Files | `files_read, files_written`: paths, sorted, 200 at most each; `files_more` counts the rest |
| Commands | `bash_calls`, `command_heads` (a map of first word to calls) |
| Git | `commits` (`sha7`, `branch`), `prs` (`number`, `repo`) |
| Errors | `error_calls` (`seq`, `tool`), `harness_errors` |
| Ending | `end_state`, `last_seq`, `open_call` |
| Provenance | `complete`: false when the log has a line that is not valid JSON |

No full command, tool output or message text is a column, except `title` and `first_request`. A word of those two
that looks like a secret becomes `[redacted]`: `NAME=value` (also `--token=value`, after `export` or `env`, and a
quoted or escaped value; a quote that never closes takes the rest of the text), the value of an `Authorization`
or API-key header (`:` or `=`; the whole value, to its closing quote or the end of the line) and of `Bearer`, `user:password@` or `:password@` in a URL, the key prefixes of common services (`ghp_`, `AKIA`, `sk-`, `xoxb-`, `eyJ` and
others), and any word with a run of 28 or more letters, digits and `_+=-` that has both a letter and a digit. The
other words stay, with one space between them. The rule is by word shape, so it can miss a secret that has no such
shape, and it can hide a long identifier that has a digit. `quackie_stack_redact(text)` is the same rule as a scalar
function. `command_heads` keeps the first word of a
command, after leading `NAME=value` words (a value may be quoted or escaped) and any directory
(`/usr/bin/git` is `git`). A first word that has anything but letters, digits and `_.+-/` (an equals sign, a
quote, a backslash, a dollar sign) is `other`, so a secret in an assignment is not kept. So is a first word that
is shaped like a token (`ghp_...`, `AKIA...`, `sk-ant-...`: the words `quackie_stack_redact` changes). `cd x && git commit` is `cd`.

How a column is built:

- Tools, files, commands, git and errors count the sub-agents too. `error_calls` lists only the main
  file's failed calls; `tool_errors` counts the sub-agents' as well. Turns, times, tokens and the ending
  are of the main file. `tokens_*` come from the events, and can be NULL when usage is unavailable.
- `files_read` is the `file_path` or `path` of the tools Read; `files_written` is that of Edit, Write,
  MultiEdit and NotebookEdit (tool names are compared in lower case). agy tools are not mapped: its
  file columns are empty.
- `bash_calls` and `command_heads` come from the tools Bash and `run_command`.
- `commits` is read from the result of a Bash call of `git commit`: the line `[branch sha]`. `prs` is read
  from the result of `gh pr create` or `gh pr merge`: a `github.com/<owner>/<repo>/pull/<n>` URL. Only the
  first 2000 characters of a result are searched, and a commit made through another tool is not found.
- `repo` (the git top-level of `cwd`) is not a column: it needs the disk, not the log. pi and agy logs have no branch: both branch columns are NULL.

`end_state` is the first rule that fits, from the end of the main file:

| Value | Rule |
|---|---|
| `unreadable` | no reader recognises the file: it has no JSON object, or no record of a known runtime (`runtime` is NULL). It does not stop the other rows. A file of zero bytes is `empty` |
| `empty` | the file has no events |
| `interrupted` | a tool call has no result after it, and no user or agent message comes after the call (`open_call` names the tool of the last such call). This rule is before `error`: an error result that the agent retried, with the retry still open, is `interrupted` |
| `error` | the last tool result has an error (`is_error`, or an `error` field in agy), and no user or agent message comes after it, and the harness wrote no `[Request interrupted ...]` note after it (the user stopped the call: that is `interrupted`) |
| `interrupted` | the last event is a result that no message answers (`open_call` is NULL) |
| `waiting_user` | the last event that counts is an agent message |
| `unanswered` | the last event that counts is a user (or peer) message |
| `compacted` | the last event that counts is a compaction summary |
| `other` | none of these: for example, an API error is the last event, or a pi run that the user aborted |

Thinking, startup records, harness notes and hook errors (a Stop hook that failed after the last reply) do not count as the last event; `harness_errors` counts them. `last_seq` is the `seq` of the last event.

### read_session_records

Every line of every file, verbatim, in file order. Blank lines and lines that are not JSON are kept.
`has_newline` is false only for a last line that has no final `\n`.
The records and their terminators rebuild each file:

```sql
SELECT filename,
       md5(string_agg(record || CASE WHEN has_newline THEN chr(10) ELSE '' END, '' ORDER BY source_seq)) AS rebuilt
FROM read_session_records('test/data/claude/records/**/*.jsonl')
GROUP BY filename;
```

Columns: `filename, session_id, source_seq, source_offset, record, record_type, record_subtype,
disposition, has_newline`.

### read_session_lines

One row per non-blank line, with its byte offset and its parsed JSON object (`j`).
Use it to query fields that the other functions do not extract.

```sql
SELECT source_seq, source_offset, j ->> '$.type' AS type
FROM read_session_lines('test/data/claude/errors/*.jsonl')
LIMIT 3;
```

Columns: `filename, session_id, source_seq, source_offset, line_text, j, has_newline`.

Parameters: `keep_blank := false` (also return blank lines), `all_files := false`
(also read sub-agent files whose name does not start with `agent-`).

### read_session_ledger

The lines with a disposition: `emitted` (the line gives events), `ignored` (a known record that
gives no event), `unknown` (a record type that version 1 does not know), `blank` or `invalid` (not
a JSON object). Use it to find records that the reader skips.

```sql
SELECT record_type, record_subtype, count(*)
FROM read_session_ledger('test/data/claude/proj/**/*.jsonl')
WHERE disposition = 'unknown'
GROUP BY ALL;
```

Columns: `session_id, runtime, source_seq, source_offset, source_id, record_type, record_subtype,
disposition, record, filename, has_newline`.

Parameters: as for `read_session_lines`.

## Runtimes

`read_session_ledger` detects the runtime of each file, in this order. The other functions use it.

1. **pi**: the first line that is not blank is a `{"type": "session"}` header.
2. **codex** requires a first nonblank `session_meta` record with a nonempty string `payload.id`.
3. **agy**: a record has `step_index`, a string `type`, and a `source` of `USER_EXPLICIT`,
   `USER_IMPLICIT`, `MODEL`, `SYSTEM` or `SYSTEM_SDK`.
4. **claude-code**: a record has `type`, `uuid` and `message`, or every record is one that the
   Claude Code ledger names (for example, a file that holds only a `last-prompt` record).

A file of JSON records that matches none gives an error that lists the runtimes.
A file with no JSON record (only lines that are not JSON) gives that error too.
An empty file and a file of blank lines have no records, so they give no events and no error.

### Codex CLI

Read a rollout file or a glob such as `~/.codex/sessions/**/rollout-*.jsonl`.

```sql
SELECT seq, turn, actor, kind, tool, content
FROM read_session_events('test/data/codex/rollout.jsonl', runtime := 'codex')
ORDER BY seq;
```

The header supplies the session id, working directory and Git branch. The latest
`turn_context` supplies the model. Each message part in a `response_item` becomes an
event. Developer and system messages supply prompts. User parts beginning with
`<environment_context>` or `# AGENTS.md instructions` are treated as harness context.
Function and custom tool results match calls by `call_id`. Cards count `exec_command`
as a shell command. Reasoning summaries and compaction messages are included.

The ledger keeps `event_msg` records, including message copies and token reports.
The event reader skips them to avoid duplicates. Token columns are NULL.
Encrypted reasoning stays in the raw records. Each rollout is a separate session.

### pi

pi writes one file per session: `~/.pi/agent/sessions/--<path>--/<timestamp>_<session-id>.jsonl`.

- `session_id` is the id in the header, not the file stem.
- One event per part of a `message` entry (`user`, `assistant`, `toolResult`), and per part of a
  `custom_message` (actor `harness`, opens a run).
- A user message of only `<cof-say>` blocks is from a peer and opens a run. Other user text opens
  a turn. A user message with no text (an image only) opens nothing.
- A `system` message gives one `system_prompt` event: its content, then each section as
  `## <name>`, in file order. A section set to `null` shows `(removed)`. A message with an empty
  body and no `toolsAdded` or `toolsRemoved` gives no event. The `skills` section gives
  one `skill_list` event, with one `- name: description` line per skill.
- An assistant message that stops with `error` or `aborted` gives an `error` event (actor
  `harness`), after its parts.
- A `bashExecution` (a user `!` command) gives a `tool_call` by the user and its `tool_result`.
- `compaction` gives a `compaction` event. `branch_summary` gives a `message` from the harness.
- Tokens come from the `usage` of each assistant message. `usage` entries, and the usage of
  compactions, branch summaries and tool results, give no token columns.
- `cof_doc_id` follows cof's pi adapter: the prefix is the header id; a message with no text uses
  its thinking; `#tu<k>` counts tool calls only; a tool result has no key.
- The file is read in line order. Branches (`parentId`) are not followed: `parent_source_id`
  keeps `parentId`, so you can rebuild the tree in SQL. `context_edit` entries are ignored.
- In `read_session_list`, `title` is the latest `session_info` name. A fork (a header with
  `parentSession`) has `parent_session_id` set and `agent_type = 'fork'`.

### agy

agy writes one folder per conversation:
`~/.gemini/antigravity-cli/brain/<conversation-id>/.system_generated/logs/`. Each line of a log is
one step.

- `session_id` is the folder name `<conversation-id>`, not the file stem (`transcript`).
- **Compact file and full file.** The folder holds `transcript.jsonl` (the compact file: agy
  truncates large outputs) and `transcript_full.jsonl` (the full file: the same steps, untruncated).
  When the input holds both files of one folder, the full file is dropped: the compact file is the
  record, because cof's offsets come from it. A full file read alone is read like a compact file,
  with `cof_doc_id` NULL. A truncated step keeps the truncated text, and `data.truncated_fields`
  names the fields. `read_session_records` keeps both files.
- Steps and kinds:
  - `USER_INPUT` gives a `message`. A request of only `<cof-say>` blocks is from a peer and opens
    a run; a `USER_IMPLICIT` step is the harness and opens a run; other user steps open a turn.
    `content` is the step's text verbatim; `data.request` holds the cleaned request (the inner
    text of `<USER_REQUEST>`, else the text without the metadata blocks).
  - `PLANNER_RESPONSE` gives a `thinking`, a `message` and one `tool_call` per call, in that
    order. A missing or empty field gives no event. `data.input` holds the call's `args`, with
    each string value that is JSON text parsed; `data.args` keeps the raw object.
  - `GENERIC` gives a `tool_result`. A typed result step (`VIEW_FILE`, `RUN_COMMAND`,
    `LIST_DIRECTORY`, `CODE_ACTION`, `GREP_SEARCH`, ...) gives a `tool_result` only when it pairs
    with a call of its own tool; else it is `unknown` in the ledger and gives no event.
  - `SYSTEM_MESSAGE` gives a `message` from the harness and opens a run.
  - `CHECKPOINT` gives a `compaction`; its token counts stay in `data`.
  - `ERROR_MESSAGE` gives an `error` (actor `harness`), with `content`, else `error`.
  - Any other step type is `unknown` in the ledger.
- **The call id is synthetic: agy writes none.** The call `k` (from 0) of step `S` gets
  `call_id = '<S>.<k>'`, where `<S>` is the step's `step_index`. Results pair with calls in file
  order: the `m`-th result step after a planner step with calls answers its call `m`. A user step
  ends the pairing, and a result with no call left has `call_id` NULL (a late result). A paired
  result has `data.paired = 'order'` and `tool` set to its call's name. Do not take this id as one
  that agy wrote.
- Tokens come from the planner step: `input_tokens`, `output_tokens` and `cache_read_tokens`.
  agy writes no cache-write count, so `tokens_cache_write` is NULL.
- `cof_doc_id` follows cof's agy adapter: the prefix is the folder id; a planner step with no
  content uses its thinking; `#tu<k>` counts tool calls only; a `GENERIC` result has a key with no
  suffix; a user step whose cleaned request is empty, and a `USER_IMPLICIT` step, have no key.
- No step carries the system prompt or the skill list, so agy gives no `system_prompt` or
  `skill_list` events.
- In `read_session_list`, `started_at` and `ended_at` come from `created_at`. `title`, `cwd` and
  the parent of a sub-agent are only in agy's `conversation_summaries.db`, which quackie_stack does
  not read: they are NULL. A sub-agent is its own folder, read as its own session, and
  `subagents := false` does not remove it.

### opencode

opencode (1.19.6) keeps every session in one sqlite database, by default
`~/.local/share/opencode/opencode.db`. `read_text` cannot read a database, and `sqlite_scan` takes
one path, not a glob. So opencode has its own entries, which take the database path (`db`) and read
it live:

```sql
INSTALL sqlite; LOAD sqlite;   -- required: the opencode entries read through the core sqlite extension
SELECT * FROM read_opencode_events('~/.local/share/opencode/opencode.db');
```

| Entry | Same columns as |
|---|---|
| `read_opencode_events(db, subagents := true)` | `read_session_events` |
| `read_opencode_ledger(db, subagents := true)` | `read_session_ledger` |
| `read_opencode_list(db, subagents := true)` | `read_session_list` |
| `read_opencode_session(db, subagents := true, parse_messages := ['user', 'agent'], filename := true)` | `read_session` |

A database in a glob of `read_session_events` still fails with the UTF-8 error of `read_text`.

- **The fence.** Only `quackie_stack_opencode_records` reads the database. Each of its SELECTs names one
  table by a string literal and names its columns: `session`, `project`, `message` and `part`. It uses
  no `*` and no `ATTACH`. It does not read `account`, `control_account`, `credential`,
  `session_share`, any other table, or the `share_url`, `permission`, `revert`, `metadata` and summary
  columns of `session`. `test/sql/opencode_fence.test` checks the definition, and searches every output
  column of every entry for the marker values of the fixture's dummy fenced rows.
- **v1 tables.** The entries read the v1 tables `message` and `part`, not `session_message`. Measured on
  one 1.19.6 database: all 9 sessions had v1 rows and none had `session_message` rows.
- `filename` is `<db>#<session id>`: one database holds many sessions, and each session is one document.
  `source_seq` is the order of the records in the session: the session, its project, then each message
  by `(time_created, id)`, each followed by its parts by id. `source_offset` is NULL: a row has no byte
  offset. `source_id` is the part id (the message id for a message-level event); `parent_source_id`
  is the message id.
- Parts and kinds (`ignored` and `unknown` are ledger dispositions with no event):
  - `text` gives a `message`. In a user message, the first text part opens a turn; a message of only
    `<cof-say>` blocks is a peer and opens a run; a synthetic text (`synthetic = true`, such as the
    "Continue if you have next steps" message after a compaction) is the harness and opens a run. An
    ignored text is emitted with `data.ignored = true`.
  - `reasoning` gives a `thinking`. `file` gives a `message` whose content is the file name, else the
    url when it is not a `data:` url; `data.mime` and `data.url_kind` stay.
  - `tool` gives a `tool_call` and, when its state is `completed` or `error`, a `tool_result` with the
    same `call_id` (opencode's `callID`) and `tool`. A failed tool has `data.is_error = true` and no
    `error` event. A `pending` or `running` tool has no result yet.
  - `subtask` gives a `tool_call` with `tool = 'subtask'`, actor `user`, and the part id as
    `call_id` (opencode writes none). It opens a run.
  - `compaction` gives a `compaction`. `retry` gives an `error` with `data.attempt`.
  - An assistant message with `error` gives an `error` after its parts, with `data.error_name`
    (`MessageAbortedError` when the user stopped it). A user message with a `system` text gives a
    `system_prompt` with `data.partial = true`: opencode does not store its full system prompt.
  - `agent`, `step-start`, `step-finish`, `snapshot` and `patch` are `ignored`. Any other part type is
    `unknown`. A row whose `data` is not a JSON object is `invalid`.
- Tokens and the model come from the assistant message (`tokens.input`, `tokens.output`,
  `tokens.cache.read`, `tokens.cache.write`; `providerID/modelID`), on its first event.
  `tokens.reasoning`, `cost`, `finish` and `summary` are in `data.record` of that event.
- `cof_doc_id` is NULL: cof indexes no opencode content.
- In `read_opencode_list`, `title`, `cwd` (`directory`), `parent_session_id` (`parent_id`) and
  `agent_type` (a child's `agent`) come from the session row; `started_at` and `ended_at` from its
  `time_created` and `time_updated`. `parent_call_id` and `git_branch` are NULL. `subagents := false`
  drops a session with a `parent_id`.
- **Reading while opencode writes.** `sqlite_scan` opens the database file read-only, but opens its
  `-wal` and `-shm` files read-write, as every WAL reader does (measured with strace). On a synthetic
  WAL database, a writer that committed every 20 ms while reads ran back to back saw no error and no
  wait (commit p50 0.7 ms, max 24 ms), and its WAL stayed bounded (4.3 MB, against 4.1 MB with no
  reader). Each read holds its snapshots only while it runs (under 1 s there): a read of a much larger
  database holds them longer, and the WAL can grow until it ends (not measured).
- **A live read is not one snapshot.** Each scan has its own read transaction (5 scans: session twice,
  project, message and part), so a read of an active session can show a part whose message is not there
  yet, or drop that part from the events. A session row and its project row can also come from
  different commits. A re-read heals it; a closed session is not affected.

### Internal macros

`quackie_stack_ev_claude_code`, `quackie_stack_ev_pi`, `quackie_stack_ev_codex` and `quackie_stack_ev_agy` are internal.
Each turns one runtime's records into event rows, before `read_session_events` numbers them.
`quackie_stack_lines` gives the lines with the runtime of each file (and, for agy, the result
pairing of each line), and `quackie_stack_cc_disposition` gives the Claude Code
disposition of one record. For opencode, `quackie_stack_opencode_records` is the fence above,
`quackie_stack_opencode_lines` gives the records of each session in order, and
`quackie_stack_ev_opencode` turns the parts into event rows. `read_opencode_events` and
`read_session_events` share their tail as one text in the C++ source. DuckDB has no private macros, so you can call them, but their columns
can change in any version.

## Limits

- **Valid UTF-8 only.** All functions read files through `read_text`. One file that is not valid
  UTF-8 (for example, a write cut inside a multi-byte character) makes the whole query fail:
  `read_text: could not read content of file ... as valid UTF-8`.
  Remove that file from the glob, or give a list of the other files.
- **Memory.** `read_session_records` sorts all lines. Its peak memory grows with the total size of the files.

## Tests

```sh
make release
make test-require
```

`make test-require` fails if a test file skips. The tests install markdown and duck_block_utils
from the community repository, so they need network access.
`scripts/make_fixtures.py` writes the synthetic logs in `test/data/claude/`.

## License

MIT. See `LICENSE`.
