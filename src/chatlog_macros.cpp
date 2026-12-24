#include "chatlog_macros.hpp"

#include "duckdb/catalog/default/default_functions.hpp"
#include "duckdb/catalog/default/default_table_functions.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"

// The reader is SQL. Each macro is one SELECT:
//
//   read_session_lines    one row per log line, with the byte offset of the line
//   read_session_ledger   the same lines with a disposition (the ledger)
//   read_session_records  every line of every file, verbatim, with its disposition and terminator
//   read_session_events   the event table: one row per message part
//   read_session_list     one row per document (a session or a sub-agent)
//   read_session          duck_blocks, built from events (and read_session_list)
//   read_session_pending  one row per tool call with no result and no later turn end
//   read_session_card     one row per top-level session: counts, tools, files, commands, git, errors, ending
//
// Internal: one front per runtime turns that runtime's records into event rows, and
// read_session_events adds the shared tail. DuckDB has no private macros, so these are public:
//
//   quackie_stack_ev_claude_code   Claude Code records to event rows
//   quackie_stack_ev_codex         Codex rollout items to event rows
//   quackie_stack_ev_pi            pi records to event rows
//   quackie_stack_ev_agy           agy (Antigravity CLI) steps to event rows
//   quackie_stack_card_events      read_session_events, but a file that no reader can read gives no events and no error
//   quackie_stack_lines            the lines, with is_pi and rt (the runtime) per file, and ap (the agy
//                                  result pairing) per line
//   quackie_stack_cc_disposition   (scalar) the Claude Code disposition of one record
//   quackie_stack_agy_pair         (scalar) the agy result pairing of the lines of one file
//   quackie_stack_card_src         (scalar) the paths of read_session_card: each path or pattern that ends in
//                                  .jsonl and has no ** also gets <path without .jsonl>/subagents/*.jsonl,
//                                  the sub-agent logs of its sessions
//   quackie_stack_redact           (scalar) a text with its secret-shaped words replaced by [redacted]
//   quackie_stack_agy_pair_steps   (C++ scalar, src/agy_pair.cpp) the pairing, from one struct per line
//
// opencode is a sqlite database, read live through the sqlite extension by its own entries:
// read_opencode_ledger, read_opencode_events, read_opencode_list and read_opencode_session (db). Internal:
//
//   quackie_stack_opencode_records   the fence: named columns of session, project, message and part
//   quackie_stack_opencode_lines     those records per session, in order, with filename <db>#<session id>
//   quackie_stack_ev_opencode        opencode parts to event rows
//
// The runtime of a file is detected per file (quackie_stack_lines): pi when the first line that is not
// blank is a {"type": "session"} header; Codex has a session_meta header with a payload id;
// agy when a record has step_index, a string type and an agy source;
// claude-code when a record has type, uuid and message, or when every record is one the
// Claude Code ledger names and there is at least one record (a JSON object).
//
// read_session needs the markdown and duck_block_utils extensions. The others need only json.
// A macro parameter replaces an unqualified column of the same name, so columns named
// filename or runtime are always qualified here.

namespace duckdb {

// clang-format off

// The Claude Code disposition of one record, from its type, its subtype and the record (a JSON
// object). read_session_ledger uses it per line; runtime detection uses it per file.
static const char *CC_DISPOSITION_SQL = R"SQL((rtype, subtype, j) AS
CASE
  WHEN rtype IN ('user', 'assistant') THEN 'emitted'
  WHEN rtype = 'attachment' THEN
    CASE WHEN subtype IN ('queued_command', 'prompt_snapshot', 'skill_listing',
                          'hook_blocking_error', 'hook_non_blocking_error') THEN 'emitted'
         -- a cancelled hook is an error only when it timed out
         WHEN subtype = 'hook_cancelled' THEN
           CASE WHEN j ->> '$.attachment.timedOut' = 'true' THEN 'emitted' ELSE 'ignored' END
         WHEN subtype IN (
           'advisor_tool', 'agent_listing_delta', 'auto_mode', 'command_permissions', 'compact_file_reference',
           'credential_org', 'critical_system_reminder', 'date', 'deferred_tools_delta', 'deferred_tools_record',
           'edited_text_file', 'environment', 'file', 'hook_additional_context', 'hook_success', 'instructions',
           'invoked_skills', 'mcp_instructions_delta', 'model', 'remote_session_change', 'session_context',
           'silent_turn_reminder', 'total_tokens_reminder') THEN 'ignored'
         ELSE 'unknown' END
  WHEN rtype = 'system' AND subtype IN ('model_refusal_fallback', 'model_refusal_no_fallback') THEN 'emitted'
  WHEN rtype IN (
      'agent-name', 'ai-title', 'api-request', 'api-request-blob', 'api-request-shape', 'artifact-autoreact-ledger',
      'artifact-comment-monitor', 'atis-latch', 'bridge-session', 'continued-in', 'cost-state', 'custom-title',
      'data-flow-incomplete', 'data-flow-records', 'derived-from', 'failed', 'file-history-delta',
      'file-history-snapshot', 'fork-context-ref', 'frame-link', 'history-suppression', 'isolation-latch',
      'last-prompt', 'launched', 'mode', 'permission-mode', 'pr-link', 'progress', 'queue-operation', 'result',
      'session-owner', 'started', 'summary', 'system', 'tools-used') THEN 'ignored'
  ELSE 'unknown'
END
)SQL";

// The agy result pairing of one file, from the list of its lines: one struct per line (res, cid, tool) for
// a candidate (a MODEL step that is not a planner step), else NULL. agy writes no call id, so results pair
// with calls by file order (design 2.2). The SQL reads one small struct per line; the pairing itself is the
// C++ scalar quackie_stack_agy_pair_steps (src/agy_pair.cpp), which states the rule. In SQL the pairing was
// a reduce under nested lambdas, and its bind cost was paid by every query, Claude Code too (M, T14).
static const char *AGY_PAIR_SQL = R"SQL((ls) AS
quackie_stack_agy_pair_steps(list_transform(ls, lambda x: CASE WHEN json_valid(x) AND json_type(x) = 'OBJECT'
    THEN struct_pack(t := x::JSON ->> '$.type', s := x::JSON ->> '$.source', si := x::JSON ->> '$.step_index',
                     nc := coalesce(json_array_length(x::JSON, '$.tool_calls'), 0)::BIGINT,
                     nm := json_extract_string(x::JSON, '$.tool_calls[*].name')) END))
)SQL";

// The paths that read_session_card reads: the list of its input, and, for each path or pattern that ends in .jsonl and has
// no **, the sub-agent logs of its sessions. A recursive pattern reaches the sub-agent logs itself. A pattern that matches
// nothing gives no file, so the added patterns do no harm when a session has no sub-agent.
static const char *CARD_SRC_SQL = R"SQL((src) AS
flatten(list_transform(CASE WHEN typeof(src) = 'VARCHAR' THEN [src::VARCHAR] ELSE TRY_CAST(src AS VARCHAR[]) END,
    lambda p: CASE WHEN contains(p, '**') OR NOT ends_with(p, '.jsonl') THEN [p]
                   ELSE [p, regexp_replace(p, '\.jsonl$', '/subagents/*.jsonl')] END))
)SQL";

// The words of a text that look like a secret, replaced by [redacted]; the other words stay, with one space
// between them. The rule is by word shape, and it fails closed: a quote that never closes takes the rest of
// the text. The shapes: NAME=value (also --token=value, and after export or env; the value may be quoted or
// escaped), Authorization and API-key headers (a quoted value to its closing quote, or one or two words: a scheme and a value; it does not
// run into the next NAME=value or option) and Bearer values,
// user:password@ or :password@ in a URL, the key prefixes of the common services, and any
// word with a run of 28 or more letters, digits and _+=- that has both a letter and a digit (a word that does not start
// with / may hold / too: base64 has it). A quote inside an unquoted header value does not end the value.
static const char *REDACT_SQL = R"SQL((s) AS
array_to_string(list_transform(string_split_regex(trim(
    regexp_replace(regexp_replace(regexp_replace(regexp_replace(s,
        '(?i)(?:\bproxy-authorization|\bauthorization|\bx-api-key|\bapi-key|\bx-auth-token)(?:\\*["''])?\s*[:=]\s*(?:\\*"+[^"\r\n]*|\\*(?:'')+[^''\r\n]*|(?:[A-Za-z0-9_.-]+\s+)?(?:\\*["''])+[^\s"''][^"''\r\n]*|[^\s"'']+(?:["''][^\s"'']+)*(?:\s+[^\s"''=-](?:[^\s"''=]|["''][^\s"''=])*(?:\s|$|["'']))?)|\bbearer\s+(?:\\*["''])?[^\s"'']+', '[redacted]', 'gs'),
        '-{0,2}[A-Za-z_][A-Za-z0-9_.-]*=(?:"(?:[^"\\]|\\.)*(?:"|\\?$)|''[^'']*(?:''|$)|\\(?:.|$)|[^\s"''\\])*', '[redacted]', 'gs'),
        '[^\s/:@"'']*:[^\s/@"'']+@[^\s"'']*', '[redacted]', 'g'),
        '\b(?:gh[pousr]_|github_pat_|glpat-|xox[abprs]-|s[kp]-|rk-|AKIA|ASIA|AIza|ya29\.|eyJ)[A-Za-z0-9_.-]{8,}', '[redacted]', 'g')),
    '\s+'),
    lambda w: CASE WHEN (regexp_matches(w, '[A-Za-z0-9_+=-]{28,}') OR regexp_matches(w, '^[A-Za-z0-9_+=-][A-Za-z0-9_+=/-]{27,}$')) AND regexp_matches(w, '[0-9]') AND regexp_matches(w, '[A-Za-z]')
                   THEN '[redacted]' ELSE w END), ' ')
)SQL";

// The lines, with two per-file columns: is_pi and rt (the runtime). Both are computed once per
// file, from the list of its lines, before the unnest: a window over the lines (PARTITION BY the
// file) would hold every line in memory.
static const char *INTERNAL_LINES_SQL = R"SQL(
WITH files AS (
    SELECT t.filename AS fn, t.content AS body,
           -- a line that starts with {"step_index": (agy writes that key first): the gate of the agy
           -- result pairing. A test on rt there would make every query detect the runtimes, because
           -- the unnest of the pairing cannot be pruned
           starts_with(t.content, '{"step_index":') OR contains(t.content, chr(10) || '{"step_index":') AS agy_like
    FROM read_text(src) t
    WHERE (NOT contains(t.filename, '/subagents/')
           OR (subagents AND (all_files OR starts_with(parse_filename(t.filename), 'agent-'))))
      -- only_rt := 'agy' (the agy front): a file with no step_index key cannot be agy, so it is not split
      AND (only_rt IS DISTINCT FROM 'codex' OR contains(t.content, '"session_meta"'))
      AND (only_rt IS DISTINCT FROM 'agy' OR contains(t.content, '"step_index"'))
), split AS (
    -- agy_id: the agy conversation folder, three levels above the file (the stem is transcript). It is
    -- a path rule, not a runtime rule: a query that needs only session_id then does not detect runtimes
    SELECT fn, agy_like, string_split(body, chr(10)) AS ls,
           nullif(regexp_extract(fn, '([^/]+)/\.system_generated/logs/[^/]+$', 1), '') AS agy_id
    FROM files
), headed AS (
    -- a pi file: its first line that is not blank is the session header. Its id is the session id; the
    -- stem is <ts>_<id>. Only a file whose line 1 is blank pays for the filter
    SELECT fn, ls, agy_id, agy_like, CASE WHEN json_valid(h1) THEN h1::JSON END AS j1
    FROM (SELECT *, CASE WHEN trim(ls[1], E' \t\r') <> '' THEN ls[1]
                         ELSE list_filter(ls, lambda x: trim(x, E' \t\r') <> '')[1] END AS h1 FROM split)
), shaped AS (
    SELECT fn, ls, agy_id, agy_like,
           CASE WHEN j1 ->> '$.type' = 'session'
                THEN coalesce(j1 ->> '$.id', regexp_extract(parse_filename(fn, true), '[^_]*$')) END AS pi_id,
           CASE WHEN j1 ->> '$.type' = 'session_meta' AND json_type(j1, '$.payload.id') = 'VARCHAR'
                THEN nullif(j1 ->> '$.payload.id', '') END AS codex_id,
           -- per line: has step_index, source, type, uuid, message (one parse); NULL when not JSON
           CASE WHEN coalesce(j1 ->> '$.type', '') <> 'session' AND codex_id IS NULL
                THEN list_transform(ls, lambda x: CASE WHEN json_valid(x)
                                                        THEN json_exists(x, ['$.step_index', '$.source', '$.type', '$.uuid', '$.message']) END)
           END AS ks
    FROM headed
), detected AS (
    -- pi and Codex have session headers
    -- agy when a record has step_index, a string type and an agy
    -- source; claude-code when a record has type, uuid and message, or when no record is unknown to the
    -- Claude Code ledger
    SELECT fn, ls, codex_id, pi_id, agy_id, agy_like,
           CASE WHEN pi_id IS NOT NULL THEN 'pi'
                WHEN codex_id IS NOT NULL THEN 'codex'
                -- the cheap key test first: only a file that passes it pays for the value test
                WHEN coalesce(list_bool_or(list_transform(ks, lambda k: k[1] AND k[2] AND k[3])), false)
                     AND coalesce(list_bool_or(list_transform(ls, lambda x:
                           CASE WHEN json_valid(x) AND json_type(x) = 'OBJECT'
                                THEN json_type(x::JSON, '$.type') = 'VARCHAR'
                                     AND x::JSON ->> '$.source' IN ('USER_EXPLICIT', 'USER_IMPLICIT', 'MODEL', 'SYSTEM', 'SYSTEM_SDK')
                                     AND json_exists(x, '$.step_index') END)), false) THEN 'agy'
                WHEN coalesce(list_bool_or(list_transform(ks, lambda k: k[3] AND k[4] AND k[5])), false) THEN 'claude-code'
                -- its own branch: CASE reads the dispositions only for a file no branch above matched. The
                -- result is NULL when no line is a JSON object (no record to recognise): no runtime matches
                WHEN list_bool_or(list_transform(ls, lambda x:
                           CASE WHEN json_valid(x) AND json_type(x) = 'OBJECT'
                                THEN quackie_stack_cc_disposition(x::JSON ->> '$.type',
                                       CASE x::JSON ->> '$.type' WHEN 'attachment' THEN x::JSON ->> '$.attachment.type'
                                                                 WHEN 'system' THEN x::JSON ->> '$.subtype' END,
                                       x::JSON) = 'unknown' END)) = false
                  THEN 'claude-code'
           END AS rt
    FROM shaped
), kept AS (
    -- only_rt: the front of one runtime reads only the files of that runtime; the unnest and the
    -- offset window then skip the other files
    SELECT * FROM detected WHERE only_rt IS NULL OR rt = only_rt
), numbered AS (
    -- ap: the agy result pairing, one value per line (quackie_stack_agy_pair). It sits in this projection,
    -- not in CTEs of its own: each extra step over the per-file rows cost every file time, although
    -- CASE WHEN agy_like skips the pairing (synthA, 5000 Claude Code files: about 0.17 s at da740da, F1).
    -- For a file that is not agy, ap is NULL and unnest pads it with NULL
    SELECT fn, unnest(ls) AS line_text, unnest(CASE WHEN agy_like THEN quackie_stack_agy_pair(ls) END) AS ap,
           generate_subscripts(ls, 1) AS source_seq, len(ls) AS nl, codex_id, pi_id, rt, agy_id
    FROM kept
), offsets AS (
    -- source_offset is the byte offset of the line: cof's seq
    SELECT fn, source_seq, line_text, ap, nl, codex_id, pi_id, rt, agy_id,
           (sum(strlen(line_text) + 1) OVER (PARTITION BY fn ORDER BY source_seq) - strlen(line_text) - 1)::BIGINT AS source_offset
    FROM numbered
), parsed AS (
    SELECT *, CASE WHEN json_valid(line_text) THEN line_text::JSON END AS jj
    FROM offsets
    -- keep_blank keeps blank lines, but not the empty piece after a final \n
    WHERE CASE WHEN keep_blank THEN NOT (source_seq = nl AND line_text = '')
               ELSE trim(line_text, E' \t\r') <> '' END
), named AS (
    SELECT *, contains(fn, '/subagents/') AS is_sub,
           regexp_extract(fn, '([^/]+)/subagents/', 1) AS root_id
    FROM parsed
)
SELECT fn AS filename,
       CASE WHEN pi_id IS NOT NULL THEN pi_id
            WHEN codex_id IS NOT NULL THEN codex_id
            WHEN agy_id IS NOT NULL THEN agy_id
            WHEN is_sub THEN root_id || '/' || parse_filename(fn, true) ELSE parse_filename(fn, true) END AS session_id,
       source_seq::BIGINT AS source_seq, source_offset, line_text,
       CASE WHEN json_type(jj) = 'OBJECT' THEN jj END AS j,
       -- only the last piece of a file lacks its \n: a line has its \n when another piece follows it
       source_seq < nl AS has_newline,
       pi_id IS NOT NULL AS is_pi, rt, ap
FROM named
)SQL";

static const char *LINES_SQL = R"SQL(
SELECT l.filename, l.session_id, l.source_seq, l.source_offset, l.line_text, l.j, l.has_newline
FROM quackie_stack_lines(src, subagents := subagents, keep_blank := keep_blank, all_files := all_files) l
)SQL";

static const char *RECORDS_SQL = R"SQL(
WITH typed AS (
    SELECT l.*, l.j ->> '$.type' AS record_type,
           CASE WHEN l.is_pi THEN
                  CASE l.j ->> '$.type' WHEN 'message' THEN l.j ->> '$.message.role' WHEN 'usage' THEN l.j ->> '$.kind'
                                        WHEN 'custom' THEN l.j ->> '$.customType'
                                        WHEN 'custom_message' THEN l.j ->> '$.customType' END
                WHEN l.rt = 'codex' THEN l.j ->> '$.payload.type'
                WHEN l.rt = 'agy' THEN l.j ->> '$.source'
                ELSE
           CASE l.j ->> '$.type' WHEN 'attachment' THEN l.j ->> '$.attachment.type'
                                 WHEN 'system' THEN l.j ->> '$.subtype' END END AS record_subtype
    FROM quackie_stack_lines(src, subagents := subagents, keep_blank := keep_blank, all_files := all_files) l
), disposed AS (
SELECT t.*,
       CASE
         WHEN trim(t.line_text, E' \t\r') = '' THEN 'blank'
         WHEN t.j IS NULL THEN 'invalid'
         WHEN t.is_pi THEN
           CASE WHEN t.record_type = 'message' THEN
                  CASE WHEN t.record_subtype IN ('system', 'user', 'assistant', 'toolResult', 'bashExecution') THEN 'emitted'
                       ELSE 'unknown' END
                WHEN t.record_type IN ('compaction', 'branch_summary', 'custom_message') THEN 'emitted'
                WHEN t.record_type IN ('session', 'model_change', 'thinking_level_change', 'usage', 'custom', 'label',
                                       'session_info', 'context_edit') THEN 'ignored'
                ELSE 'unknown' END
         WHEN t.rt = 'codex' THEN
           CASE WHEN t.record_type = 'compacted' THEN 'emitted'
                WHEN t.record_type IN ('session_meta', 'turn_context', 'event_msg') THEN 'ignored'
                WHEN t.record_type = 'response_item' THEN
                  CASE WHEN t.record_subtype IN ('function_call', 'function_call_output', 'custom_tool_call',
                                                 'custom_tool_call_output') THEN 'emitted'
                       WHEN t.record_subtype = 'message' AND t.j ->> '$.payload.role' IN ('assistant','user','developer','system')
                         THEN CASE WHEN json_array_length(t.j, '$.payload.content') > 0 THEN 'emitted' ELSE 'ignored' END
                       WHEN t.record_subtype = 'reasoning'
                         THEN CASE WHEN json_array_length(t.j, '$.payload.summary') > 0 THEN 'emitted' ELSE 'ignored' END
                       ELSE 'unknown' END
                ELSE 'unknown' END
         WHEN t.rt = 'agy' THEN
           CASE WHEN t.record_type IN ('USER_INPUT', 'PLANNER_RESPONSE', 'GENERIC', 'SYSTEM_MESSAGE', 'CHECKPOINT', 'ERROR_MESSAGE')
                  OR coalesce(t.ap.res, false) THEN 'emitted'
                ELSE 'unknown' END
         ELSE quackie_stack_cc_disposition(t.record_type, t.record_subtype, t.j)
       END AS disposition
FROM typed t
)
SELECT t.session_id, t.rt AS runtime, t.source_seq, t.source_offset,
       CASE WHEN t.is_pi THEN t.j ->> '$.id' WHEN t.rt = 'codex' THEN t.j ->> '$.payload.id'
            WHEN t.rt = 'agy' THEN t.j ->> '$.step_index' ELSE t.j ->> '$.uuid' END AS source_id,
       t.record_type, t.record_subtype, t.disposition,
       t.line_text AS record, t.filename, t.has_newline
FROM disposed t
)SQL";

// every line of every file, verbatim: the records plus has_newline rebuild each file byte for byte
static const char *RAW_RECORDS_SQL = R"SQL(
SELECT r.filename, r.session_id, r.source_seq, r.source_offset, r.record, r.record_type, r.record_subtype,
       r.disposition, r.has_newline
FROM read_session_ledger(src, subagents := subagents, keep_blank := true, all_files := true) r
ORDER BY r.filename, r.source_seq
)SQL";

// The Claude Code front: Claude Code records to event rows. read_session_events adds the shared tail.
static const char *EV_CLAUDE_CODE_SQL = R"SQL(
WITH ln AS MATERIALIZED (
    SELECT l.filename AS fn, l.session_id AS sid, l.source_seq, l.source_offset, l.j,
           l.j ->> '$.type' AS rtype, l.j ->> '$.attachment.type' AS atype,
           parse_filename(l.filename, true) AS stem
    -- only_rt: read_session_events filters each front to the files of its runtime, but that filter does
    -- not reach the lines, so without it this front parsed every pi and agy line too
    FROM quackie_stack_lines(src, subagents := subagents, only_rt := 'claude-code') l
    WHERE (l.j ->> '$.type' IN ('user', 'assistant', 'attachment')
           OR (l.j ->> '$.type' = 'system' AND l.j ->> '$.subtype' IN ('model_refusal_fallback', 'model_refusal_no_fallback')))
), msg AS (
    SELECT *,
           CASE json_type(j, '$.message.content')
             WHEN 'VARCHAR' THEN [json_object('type', 'text', 'text', j ->> '$.message.content')]
             WHEN 'ARRAY' THEN CAST(j -> '$.message.content' AS JSON[])
             ELSE []::JSON[] END AS parts
    FROM ln WHERE rtype IN ('user', 'assistant')
), rec AS (
    SELECT *,
           trim(array_to_string(list_transform(list_filter(parts, lambda p: p ->> '$.type' = 'text'),
                                               lambda p: p ->> '$.text'), ''), E' \t\r\n') AS text_all,
           len(list_filter(parts, lambda p: p ->> '$.type' = 'tool_result')) > 0 AS has_result,
           j ->> '$.origin.kind' AS origin,
           coalesce(j ->> '$.isMeta' = 'true', false) AS is_meta,
           coalesce(j ->> '$.isSidechain' = 'true', false) AS is_side,
           coalesce(j ->> '$.isCompactSummary' = 'true', false) AS is_compact,
           j ->> '$.promptId' AS prompt_id
    FROM msg
), calls AS (
    -- the tool of each call, by its id in its file: a tool result names it, as a pi result does
    SELECT fn, p ->> '$.id' AS cid, any_value(p ->> '$.name') AS tname
    FROM (SELECT fn, unnest(parts) AS p FROM rec
          WHERE rtype = 'assistant' AND j ->> '$.isApiErrorMessage' IS DISTINCT FROM 'true')
    WHERE p ->> '$.type' IN ('tool_use', 'server_tool_use') AND p ->> '$.id' IS NOT NULL
    GROUP BY ALL
), opener AS (
    SELECT fn, prompt_id, min(source_seq) AS source_seq FROM rec
    WHERE rtype = 'user' AND prompt_id IS NOT NULL GROUP BY fn, prompt_id
), urec AS (
    SELECT r.*,
           CASE
             WHEN r.is_compact THEN NULL
             WHEN r.origin = 'human' THEN 'turn'
             WHEN r.has_result OR o.source_seq IS NULL THEN NULL
             -- logs without origin.kind: plain typed text still opens a turn
             WHEN r.origin IS NULL AND NOT r.is_meta AND NOT r.is_side AND r.text_all <> ''
                  AND NOT regexp_matches(r.text_all, '^(<|\[Request interrupted|Another Claude session|Caveat:)') THEN 'turn'
             ELSE 'run' END AS trig,
           CASE
             WHEN r.is_compact THEN 'harness'
             WHEN r.origin = 'human' THEN 'user'
             WHEN r.origin IN ('peer', 'coordinator') THEN 'peer'
             WHEN r.origin IS NOT NULL OR r.is_meta THEN 'harness'
             WHEN r.is_side THEN 'peer'
             WHEN starts_with(r.text_all, 'Another Claude session') THEN 'peer'
             WHEN regexp_matches(r.text_all, '^(<|\[Request interrupted|Caveat:)') THEN 'harness'
             ELSE 'user' END AS who,
           -- cof indexes no text doc for text that is only injected blocks
           trim(regexp_replace(r.text_all,
                '<cross-session-message\b[^>]*>.*?</cross-session-message>|<agent-message\b[^>]*>.*?</agent-message>|<task-notification\b[^>]*>.*?</task-notification>|<system-reminder\b[^>]*>.*?</system-reminder>',
                '', 'gs'), E' \t\r\n') <> '' AS has_own_text
    FROM rec r LEFT JOIN opener o ON o.fn = r.fn AND o.source_seq = r.source_seq
    WHERE r.rtype = 'user'
), upart AS (
    SELECT *, unnest(parts) AS part, generate_subscripts(parts, 1) - 1 AS i FROM urec
), ures AS (
    -- no call with the id in the file: tname is NULL
    SELECT u.*, k.tname,
           CASE WHEN json_type(u.part, '$.content') = 'ARRAY' AND json_array_length(u.part, '$.content') > 0
                THEN CAST(u.part -> '$.content' AS JSON[]) ELSE [u.part -> '$.content'] END AS subs
    FROM upart u LEFT JOIN calls k ON k.fn = u.fn AND k.cid = u.part ->> '$.tool_use_id'
    WHERE u.part ->> '$.type' = 'tool_result'
), usub AS (
    SELECT *, unnest(subs) AS sub, generate_subscripts(subs, 1) - 1 AS n FROM ures
), apart AS (
    SELECT *, unnest(parts) AS part, generate_subscripts(parts, 1) - 1 AS i,
           j ->> '$.message.model' AS mdl
    FROM rec WHERE rtype = 'assistant' AND j ->> '$.isApiErrorMessage' IS DISTINCT FROM 'true'
), ev AS (
    -- user text, images and compaction summaries
    SELECT fn, sid, source_seq, source_offset, (i * 1000)::BIGINT AS source_part, j,
           CASE WHEN i = 0 THEN trig END AS trig,
           who AS actor,
           CASE WHEN is_compact THEN 'compaction' ELSE 'message' END AS kind,
           NULL::VARCHAR AS tool, NULL::VARCHAR AS call_id,
           CASE WHEN part ->> '$.type' = 'text' THEN 'markdown' ELSE 'json' END AS format,
           CASE WHEN part ->> '$.type' = 'text' THEN part ->> '$.text' ELSE part::VARCHAR END AS content,
           CASE WHEN i = 0 THEN json_object('origin', origin, 'meta', is_meta)::VARCHAR END AS data,
           CASE WHEN NOT is_side AND part ->> '$.type' = 'text' AND text_all <> '' AND (is_compact OR has_own_text)
                THEN stem || ':' || source_offset END AS cof_doc_id,
           NULL::VARCHAR AS mid
    FROM upart WHERE part ->> '$.type' IS DISTINCT FROM 'tool_result'
    UNION ALL
    -- tool results: one event per sub-part
    SELECT fn, sid, source_seq, source_offset, (i * 1000 + n)::BIGINT, j, NULL, 'tool', 'tool_result', tname,
           part ->> '$.tool_use_id',
           CASE WHEN sub IS NULL OR json_type(sub) = 'VARCHAR' OR sub ->> '$.type' = 'text' THEN 'text' ELSE 'json' END,
           CASE WHEN json_type(sub) = 'VARCHAR' THEN sub ->> '$' WHEN sub ->> '$.type' = 'text' THEN sub ->> '$.text'
                ELSE sub::VARCHAR END,
           json_object('is_error', part -> '$.is_error')::VARCHAR,
           CASE WHEN NOT is_side AND trim(CASE json_type(part, '$.content')
                       WHEN 'VARCHAR' THEN part ->> '$.content'
                       WHEN 'ARRAY' THEN array_to_string(list_transform(list_filter(subs, lambda s: s ->> '$.type' = 'text'),
                                                                       lambda s: s ->> '$.text'), '')
                       ELSE '' END, E' \t\r\n') <> ''
                THEN stem || ':' || source_offset || '#tr' || i END,
           NULL
    FROM usub
    UNION ALL
    -- assistant parts
    SELECT fn, sid, source_seq, source_offset, (i * 1000)::BIGINT, j, NULL,
           CASE WHEN part ->> '$.type' = 'advisor_tool_result' THEN 'tool' ELSE 'agent' END,
           CASE part ->> '$.type' WHEN 'text' THEN 'message' WHEN 'thinking' THEN 'thinking' WHEN 'tool_use' THEN 'tool_call'
                WHEN 'server_tool_use' THEN 'tool_call' WHEN 'advisor_tool_result' THEN 'tool_result' ELSE 'other' END,
           part ->> '$.name', coalesce(part ->> '$.id', part ->> '$.tool_use_id'),
           CASE part ->> '$.type' WHEN 'text' THEN 'markdown' WHEN 'thinking' THEN 'text' ELSE 'json' END,
           CASE part ->> '$.type' WHEN 'text' THEN part ->> '$.text' WHEN 'thinking' THEN part ->> '$.thinking'
                WHEN 'advisor_tool_result' THEN (part -> '$.content')::VARCHAR WHEN 'tool_use' THEN NULL
                WHEN 'server_tool_use' THEN NULL ELSE part::VARCHAR END,
           CASE
             WHEN part ->> '$.type' IN ('tool_use', 'server_tool_use') THEN
               json_object('input', part -> '$.input', 'record', CASE WHEN i = 0 THEN
                 json_object('model', mdl, 'usage', j -> '$.message.usage', 'stop_reason', j ->> '$.message.stop_reason') END)::VARCHAR
             WHEN i = 0 THEN json_object('record',
                 json_object('model', mdl, 'usage', j -> '$.message.usage', 'stop_reason', j ->> '$.message.stop_reason'))::VARCHAR
           END,
           CASE WHEN NOT is_side AND mdl IS DISTINCT FROM '<synthetic>' THEN
             CASE WHEN part ->> '$.type' = 'text' AND text_all <> '' THEN stem || ':' || source_offset
                  WHEN part ->> '$.type' = 'tool_use' THEN stem || ':' || source_offset || '#tu' || i END END,
           coalesce(j ->> '$.message.id', 'line-' || source_seq)
    FROM apart
    UNION ALL
    -- queued input
    SELECT fn, sid, source_seq, source_offset, 0, j,
           CASE WHEN j ->> '$.attachment.origin.kind' = 'human' THEN 'turn' END,
           CASE j ->> '$.attachment.origin.kind' WHEN 'human' THEN 'user' WHEN 'peer' THEN 'peer' ELSE 'harness' END,
           'message', NULL, NULL,
           CASE WHEN json_type(j, '$.attachment.prompt') = 'VARCHAR' THEN 'markdown' ELSE 'json' END,
           CASE WHEN json_type(j, '$.attachment.prompt') = 'VARCHAR' THEN j ->> '$.attachment.prompt'
                ELSE (j -> '$.attachment.prompt')::VARCHAR END,
           json_object('origin', j ->> '$.attachment.origin.kind', 'queued', true)::VARCHAR,
           NULL, NULL
    FROM ln WHERE rtype = 'attachment' AND atype = 'queued_command'
    UNION ALL
    -- harness errors: API errors, hook errors, timed-out hooks, model refusals
    -- a hook error names its tool call in toolUseID; the other errors have no call
    SELECT fn, sid, source_seq, source_offset, 0, j, NULL, 'harness', 'error', NULL, j ->> '$.attachment.toolUseID',
           CASE WHEN atype = 'hook_cancelled' THEN 'json' ELSE 'text' END,
           CASE WHEN rtype = 'assistant' THEN text_all
                WHEN atype = 'hook_blocking_error' THEN j ->> '$.attachment.blockingError'
                WHEN atype = 'hook_non_blocking_error' THEN j ->> '$.attachment.stderr'
                WHEN atype = 'hook_cancelled' THEN (j -> '$.attachment')::VARCHAR
                ELSE j ->> '$.content' END,
           CASE WHEN rtype = 'assistant' THEN
                  json_object('apiErrorStatus', j -> '$.apiErrorStatus', 'apiErrorType', j -> '$.apiErrorType',
                              'apiErrorCode', j -> '$.apiErrorCode', 'error', j -> '$.error')
                WHEN rtype = 'system' THEN
                  json_object('apiRefusalCategory', j -> '$.apiRefusalCategory', 'originalModel', j -> '$.originalModel',
                              'fallbackModel', j -> '$.fallbackModel')
                WHEN atype = 'hook_cancelled' THEN
                  json_object('hookName', j -> '$.attachment.hookName', 'hookEvent', j -> '$.attachment.hookEvent',
                              'timedOut', j -> '$.attachment.timedOut', 'timeoutMs', j -> '$.attachment.timeoutMs',
                              'durationMs', j -> '$.attachment.durationMs')
                ELSE json_object('hookName', j -> '$.attachment.hookName', 'hookEvent', j -> '$.attachment.hookEvent',
                                 'toolUseID', j -> '$.attachment.toolUseID', 'exitCode', j -> '$.attachment.exitCode',
                                 'blockingError', j -> '$.attachment.blockingError', 'stderr', j -> '$.attachment.stderr')
           END::VARCHAR,
           NULL, NULL
    FROM (
        SELECT fn, sid, source_seq, source_offset, j, rtype, atype, text_all FROM rec
        WHERE rtype = 'assistant' AND j ->> '$.isApiErrorMessage' = 'true'
        UNION ALL
        SELECT fn, sid, source_seq, source_offset, j, rtype, atype, NULL FROM ln
        WHERE rtype = 'system'
           OR atype IN ('hook_blocking_error', 'hook_non_blocking_error')
           OR (atype = 'hook_cancelled' AND j ->> '$.attachment.timedOut' = 'true')
    )
    UNION ALL
    -- system prompt and skill list, only when the text changes
    SELECT fn, sid, source_seq, source_offset, 0, j, NULL, 'system', kd, NULL, NULL, 'markdown', body, NULL, NULL, NULL
    FROM (
        SELECT *, CASE atype WHEN 'prompt_snapshot' THEN 'system_prompt' ELSE 'skill_list' END AS kd,
               CASE WHEN atype = 'skill_listing' THEN j ->> '$.attachment.content'
                    WHEN json_type(j, '$.attachment.systemPrompt') = 'ARRAY'
                    THEN array_to_string(CAST(j -> '$.attachment.systemPrompt' AS VARCHAR[]), chr(10))
                    ELSE j ->> '$.attachment.systemPrompt' END AS body
        FROM ln WHERE rtype = 'attachment' AND atype IN ('prompt_snapshot', 'skill_listing')
    )
    QUALIFY body IS DISTINCT FROM lag(body) OVER (PARTITION BY fn, atype ORDER BY source_seq)
)
SELECT ev.*, 'claude-code' AS runtime FROM ev
)SQL";

// The pi front: pi entries to event rows, in the same columns as the Claude Code front. Its j is a
// Claude-Code-shaped object (uuid, parentUuid, timestamp, message.model, message.usage with the
// Claude Code key names), so that the shared tail reads both runtimes unchanged.
static const char *EV_PI_SQL = R"SQL(
WITH ln AS (
    -- each record is parsed once, into the fields read below. Each JSON function call parses its whole
    -- input and keeps that parse until its result is dropped; a file of a few hundred lines is one
    -- vector, so each path read (j ->> '$.x') held a parse of the whole file: a 180 MB session needed
    -- 12 GB. A field is VARCHAR where it was read with ->>, JSON where it was read with ->
    SELECT l.filename AS fn, l.session_id AS sid, l.source_seq, l.source_offset,
           json_transform(l.line_text, '{"type": "VARCHAR", "id": "VARCHAR", "parentId": "VARCHAR",
               "timestamp": "VARCHAR", "customType": "VARCHAR", "display": "JSON", "summary": "VARCHAR",
               "fromId": "JSON", "firstKeptEntryId": "JSON", "tokensBefore": "JSON", "systemMessage": "JSON",
               "usage": "JSON", "content": "JSON",
               "message": {"role": "VARCHAR", "model": "VARCHAR", "usage": "JSON", "stopReason": "JSON",
                 "rawStopReason": "JSON", "diagnostics": "JSON", "responseModel": "VARCHAR", "provider": "VARCHAR",
                 "thinkingLevel": "VARCHAR", "toolName": "VARCHAR", "toolCallId": "VARCHAR", "isError": "JSON",
                 "details": "JSON", "nestedCalls": "JSON", "errorMessage": "VARCHAR", "command": "VARCHAR",
                 "output": "VARCHAR", "exitCode": "JSON", "cancelled": "JSON", "truncated": "JSON",
                 "toolsAdded": "JSON", "toolsRemoved": "JSON", "sections": "JSON", "content": "JSON"}}') AS r
    FROM quackie_stack_lines(src, subagents := subagents, only_rt := 'pi') l
    -- a JSON object, tested without l.j: its cast and json_type parse each line twice more
    WHERE l.is_pi AND json_valid(l.line_text) AND starts_with(ltrim(l.line_text, E' \t\r\n'), '{')
), lnf AS (
    SELECT fn, sid, source_seq, source_offset, r, r.message AS m, r.type AS rtype, r.message.role AS role,
           r.message.stopReason ->> '$' AS stop,
           coalesce(r.message.content, r.content) AS content_json
    FROM ln
), base AS (
    SELECT *,
           json_object('uuid', r.id, 'parentUuid', r.parentId, 'timestamp', r.timestamp,
                       'message', json_object('model', m.model,
                         'usage', json_object('input_tokens', m.usage -> '$.input',
                                              'output_tokens', m.usage -> '$.output',
                                              'cache_read_input_tokens', m.usage -> '$.cacheRead',
                                              'cache_creation_input_tokens', m.usage -> '$.cacheWrite'))) AS j,
           -- user and custom_message content is a string or a list; the others are lists
           CASE json_type(content_json)
             WHEN 'VARCHAR' THEN [json_object('type', 'text', 'text', content_json ->> '$')]
             WHEN 'ARRAY' THEN CAST(content_json AS JSON[])
             ELSE []::JSON[] END AS parts
    FROM lnf
), rec AS (
    SELECT *,
           trim(array_to_string(list_transform(list_filter(parts, lambda p: p ->> '$.type' = 'text'),
                                               lambda p: p ->> '$.text'), ''), E' \t\r\n') AS text_all,
           trim(array_to_string(list_transform(list_filter(parts, lambda p: p ->> '$.type' = 'thinking'),
                                               lambda p: p ->> '$.thinking'), ''), E' \t\r\n') AS think_all
    FROM base
), urec AS (
    -- a user message of only <cof-say> blocks is a peer; any other user message is the user
    SELECT *, CASE WHEN text_all <> '' AND trim(regexp_replace(text_all, '<cof-say\b[^>]*>.*?</cof-say>', '', 'gs'), E' \t\r\n') = ''
                   THEN 'peer' ELSE 'user' END AS who
    FROM rec WHERE rtype = 'message' AND role = 'user'
), upart AS (
    SELECT *, unnest(parts) AS part, generate_subscripts(parts, 1) - 1 AS i FROM urec
), apart AS (
    SELECT *, unnest(parts) AS part, generate_subscripts(parts, 1) - 1 AS i,
           json_object('model', m.model, 'usage', m.usage, 'stop_reason', stop, 'responseModel', m.responseModel,
                       'provider', m.provider, 'thinkingLevel', m.thinkingLevel) AS rj
    FROM rec WHERE rtype = 'message' AND role = 'assistant'
), rpart AS (
    -- a tool result with no content still gives one event, so that its call has a result
    SELECT *, unnest(CASE WHEN len(parts) = 0 THEN [NULL::JSON] ELSE parts END) AS part,
           generate_subscripts(CASE WHEN len(parts) = 0 THEN [NULL::JSON] ELSE parts END, 1) - 1 AS i
    FROM rec WHERE rtype = 'message' AND role = 'toolResult'
), cpart AS (
    SELECT *, unnest(parts) AS part, generate_subscripts(parts, 1) - 1 AS i FROM rec WHERE rtype = 'custom_message'
), sys AS (
    SELECT *,
           CASE json_type(m.content) WHEN 'VARCHAR' THEN m.content ->> '$' ELSE text_all END AS ctext,
           list_filter(coalesce(json_keys(m.sections), []), lambda k: k <> 'skills') AS ks,
           m.sections AS secs
    FROM rec WHERE rtype = 'message' AND role = 'system'
), sysb AS (
    SELECT *,
           -- concat_ws of all-NULL arguments is '', not NULL: nullif makes an empty body NULL. A key is read
           -- by a JSON pointer (~ and / escaped), so a key that holds a quote or a backslash is read too
           nullif(concat_ws(chr(10) || chr(10), nullif(trim(ctext, E' \t\r\n'), ''),
                     nullif(array_to_string(list_transform(ks, lambda k: '## ' || k || chr(10) || chr(10) ||
                            coalesce(secs ->> ('/' || replace(replace(k, '~', '~0'), '/', '~1')), '(removed)')),
                            chr(10) || chr(10)), '')), '') AS body,
           secs ->> '$.skills' AS skills_raw
    FROM sys
), ev AS (
    -- user text and images
    SELECT fn, sid, source_seq, source_offset, (i * 1000)::BIGINT AS source_part, j,
           CASE WHEN i = 0 AND who = 'peer' THEN 'run' WHEN i = 0 AND text_all <> '' THEN 'turn' END AS trig,
           who AS actor, 'message' AS kind, NULL::VARCHAR AS tool, NULL::VARCHAR AS call_id,
           CASE WHEN part ->> '$.type' = 'text' THEN 'markdown' ELSE 'json' END AS format,
           CASE WHEN part ->> '$.type' = 'text' THEN part ->> '$.text' ELSE part::VARCHAR END AS content,
           NULL::VARCHAR AS data,
           CASE WHEN part ->> '$.type' = 'text' AND text_all <> '' THEN sid || ':' || source_offset END AS cof_doc_id,
           NULL::VARCHAR AS mid
    FROM upart
    UNION ALL
    -- assistant parts
    SELECT fn, sid, source_seq, source_offset, (i * 1000)::BIGINT, j, NULL, 'agent',
           CASE part ->> '$.type' WHEN 'text' THEN 'message' WHEN 'thinking' THEN 'thinking' WHEN 'toolCall' THEN 'tool_call'
                ELSE 'other' END,
           CASE WHEN part ->> '$.type' = 'toolCall' THEN part ->> '$.name' END,
           CASE WHEN part ->> '$.type' = 'toolCall' THEN part ->> '$.id' END,
           CASE part ->> '$.type' WHEN 'text' THEN 'markdown' WHEN 'thinking' THEN 'text' ELSE 'json' END,
           CASE part ->> '$.type' WHEN 'text' THEN part ->> '$.text' WHEN 'thinking' THEN part ->> '$.thinking'
                WHEN 'toolCall' THEN NULL ELSE part::VARCHAR END,
           CASE WHEN part ->> '$.type' = 'toolCall'
                  THEN json_object('input', part -> '$.arguments', 'record', CASE WHEN i = 0 THEN rj END)::VARCHAR
                WHEN part ->> '$.type' = 'thinking' AND part ->> '$.redacted' = 'true'
                  THEN json_object('redacted', true, 'record', CASE WHEN i = 0 THEN rj END)::VARCHAR
                WHEN i = 0 THEN json_object('record', rj)::VARCHAR END,
           -- cof's pi adapter: text parts, else thinking parts; #tu<k> counts toolCall parts only
           CASE WHEN part ->> '$.type' = 'text' AND text_all <> '' THEN sid || ':' || source_offset
                WHEN part ->> '$.type' = 'thinking' AND text_all = '' AND think_all <> '' THEN sid || ':' || source_offset
                WHEN part ->> '$.type' = 'toolCall'
                     AND (coalesce(part ->> '$.name', '') <> ''
                          OR coalesce((part -> '$.arguments')::VARCHAR, 'null') NOT IN ('null', '{}', '[]', '""', '0', 'false'))
                  THEN sid || ':' || source_offset || '#tu' || len(list_filter(parts[1:i], lambda p: p ->> '$.type' = 'toolCall'))
           END,
           r.id
    FROM apart
    UNION ALL
    -- tool results: one event per part
    SELECT fn, sid, source_seq, source_offset, (i * 1000)::BIGINT, j, NULL, 'tool', 'tool_result',
           m.toolName, m.toolCallId,
           CASE WHEN part IS NULL OR part ->> '$.type' = 'text' THEN 'text' ELSE 'json' END,
           CASE WHEN part ->> '$.type' = 'text' THEN part ->> '$.text' ELSE part::VARCHAR END,
           CASE WHEN i = 0 THEN json_object('is_error', m.isError, 'details', m.details, 'usage', m.usage,
                                            'nestedCalls', m.nestedCalls)
                ELSE json_object('is_error', m.isError) END::VARCHAR,
           NULL, NULL
    FROM rpart
    UNION ALL
    -- harness errors: an assistant message that stopped on an error or an abort
    SELECT fn, sid, source_seq, source_offset, (len(parts) * 1000)::BIGINT, j, NULL, 'harness', 'error', NULL, NULL, 'text',
           coalesce(m.errorMessage, CASE stop WHEN 'aborted' THEN 'Operation aborted' ELSE 'error' END),
           json_object('stopReason', m.stopReason, 'rawStopReason', m.rawStopReason,
                       'diagnostics', m.diagnostics)::VARCHAR,
           NULL, NULL
    FROM rec WHERE rtype = 'message' AND role = 'assistant' AND stop IN ('error', 'aborted')
    UNION ALL
    -- a user shell command (!): a call and its result, linked by the entry id
    SELECT fn, sid, source_seq, source_offset, 0, j, NULL, 'user', 'tool_call', 'bash', r.id, 'json', NULL,
           json_object('input', json_object('command', m.command))::VARCHAR, NULL, NULL
    FROM rec WHERE rtype = 'message' AND role = 'bashExecution'
    UNION ALL
    SELECT fn, sid, source_seq, source_offset, 1000, j, NULL, 'tool', 'tool_result', 'bash', r.id, 'text',
           m.output,
           json_object('exitCode', m.exitCode, 'cancelled', m.cancelled, 'truncated', m.truncated)::VARCHAR, NULL, NULL
    FROM rec WHERE rtype = 'message' AND role = 'bashExecution'
    UNION ALL
    -- extension messages open a run
    SELECT fn, sid, source_seq, source_offset, (i * 1000)::BIGINT, j, CASE WHEN i = 0 THEN 'run' END, 'harness', 'message',
           NULL, NULL,
           CASE WHEN part ->> '$.type' = 'text' THEN 'markdown' ELSE 'json' END,
           CASE WHEN part ->> '$.type' = 'text' THEN part ->> '$.text' ELSE part::VARCHAR END,
           CASE WHEN i = 0 THEN json_object('customType', r.customType, 'display', r.display)::VARCHAR END,
           NULL, NULL
    FROM cpart
    UNION ALL
    -- compaction and branch summaries
    SELECT fn, sid, source_seq, source_offset, 0, j, NULL, 'harness',
           CASE rtype WHEN 'compaction' THEN 'compaction' ELSE 'message' END, NULL, NULL, 'markdown', r.summary,
           CASE rtype WHEN 'compaction'
             THEN json_object('firstKeptEntryId', r.firstKeptEntryId, 'tokensBefore', r.tokensBefore,
                              'systemMessage', r.systemMessage, 'usage', r.usage)
             ELSE json_object('fromId', r.fromId, 'usage', r.usage) END::VARCHAR,
           CASE WHEN rtype = 'compaction' AND trim(coalesce(r.summary, ''), E' \t\r\n') <> ''
                THEN sid || ':' || source_offset END,
           NULL
    FROM rec WHERE rtype IN ('compaction', 'branch_summary')
    UNION ALL
    -- system prompt patches and the skill list, only when the text changes
    SELECT fn, sid, source_seq, source_offset, sp, j, NULL, 'system', kd, NULL, NULL, 'markdown', b, dt, NULL, NULL
    FROM (
        SELECT fn, sid, source_seq, source_offset, 0 AS sp, j, 'system_prompt' AS kd, coalesce(body, '') AS b,
               json_object('toolsAdded', m.toolsAdded, 'toolsRemoved', m.toolsRemoved)::VARCHAR AS dt
        FROM sysb
        WHERE body IS NOT NULL OR m.toolsAdded IS NOT NULL OR m.toolsRemoved IS NOT NULL
        UNION ALL
        -- <skills> holds <skill><name>..</name><description>..</description></skill> items: one "- name: description" line each
        SELECT fn, sid, source_seq, source_offset, 1000, j, 'skill_list',
               coalesce(nullif(array_to_string(list_transform(regexp_extract_all(skills_raw, '<skill>(.*?)</skill>', 1, 's'),
                   lambda x: '- ' || trim(regexp_extract(x, '<name>(.*?)</name>', 1, 's')) || ': ' ||
                             trim(regexp_extract(x, '<description>(.*?)</description>', 1, 's'))), chr(10)), ''), skills_raw),
               json_object('section', skills_raw)::VARCHAR
        FROM sysb WHERE skills_raw IS NOT NULL
    )
    QUALIFY b IS DISTINCT FROM lag(b) OVER (PARTITION BY fn, kd ORDER BY source_seq)
)
SELECT ev.*, 'pi' AS runtime FROM ev
)SQL";

// Codex CLI rollouts mirror messages in event_msg. Read only response items and compactions.
static const char *EV_CODEX_SQL = R"SQL(
WITH ln AS (
    SELECT l.filename AS fn, l.session_id AS sid, l.source_seq, l.source_offset,
           json_transform(l.j, '{"timestamp":"VARCHAR","type":"VARCHAR","payload":{
              "type":"VARCHAR","id":"VARCHAR","role":"VARCHAR","model":"VARCHAR","phase":"VARCHAR",
              "content":"JSON[]","summary":"JSON[]","message":"VARCHAR","name":"VARCHAR",
              "call_id":"VARCHAR","arguments":"VARCHAR","input":"JSON","output":"JSON"}}') AS r
    FROM quackie_stack_lines(src, subagents := subagents, only_rt := 'codex') l
    WHERE l.j IS NOT NULL
), items AS (
    SELECT *, r.payload AS p, CASE WHEN r.type = 'compacted' THEN 'compacted' ELSE r.payload.type END AS typ,
           last_value(CASE WHEN r.type = 'turn_context' THEN r.payload.model END IGNORE NULLS)
               OVER (PARTITION BY fn ORDER BY source_seq) AS model
    FROM ln WHERE r.type IN ('turn_context', 'response_item', 'compacted')
), parts AS (
    SELECT fn, sid, source_seq, source_offset, r.timestamp AS ts, r.type AS rtype, p, typ, model,
           unnest(parts) AS part, generate_subscripts(parts, 1) - 1 AS i
    FROM (
        SELECT *, CASE WHEN typ = 'message' THEN p.content
                       WHEN typ = 'reasoning' THEN p.summary
                       ELSE [NULL::JSON] END AS parts
        FROM items WHERE r.type <> 'turn_context'
    )
), classified AS (
    SELECT *, CASE WHEN rtype = 'compacted' THEN 'compaction'
                   WHEN typ = 'reasoning' THEN 'thinking'
                   WHEN typ IN ('function_call', 'custom_tool_call') THEN 'tool_call'
                   WHEN typ IN ('function_call_output', 'custom_tool_call_output') THEN 'tool_result'
                   WHEN typ = 'message' AND p.role IN ('developer', 'system') THEN 'system_prompt'
                   WHEN typ = 'message' AND p.role IN ('user', 'assistant') THEN 'message' END AS kd,
           part ->> '$.text' AS body
    FROM parts
), actors AS (
    SELECT *, CASE WHEN kd = 'tool_result' THEN 'tool'
                   WHEN kd = 'system_prompt' THEN 'system'
                   WHEN kd = 'compaction' THEN 'harness'
                   WHEN kd = 'message' AND p.role = 'user' THEN
                     CASE WHEN starts_with(body, '<environment_context>') OR starts_with(body, '# AGENTS.md instructions')
                          THEN 'harness' ELSE 'user' END
                   ELSE 'agent' END AS who
    FROM classified WHERE kd IS NOT NULL
)
SELECT fn, sid, source_seq, source_offset, i * 1000 AS source_part,
       json_object('uuid', p.id, 'timestamp', ts, 'message', json_object('model', model)) AS j,
       CASE WHEN who = 'user' AND row_number() OVER (PARTITION BY fn, source_seq, who ORDER BY i) = 1
            THEN 'turn' END AS trig, who AS actor, kd AS kind,
       CASE WHEN kd IN ('tool_call', 'tool_result') THEN
           last_value(CASE WHEN kd = 'tool_call' THEN p.name END IGNORE NULLS)
               OVER (PARTITION BY fn, p.call_id ORDER BY source_seq) END AS tool,
       p.call_id AS call_id,
       CASE WHEN kd = 'tool_call' THEN 'json'
            WHEN kd IN ('tool_result', 'thinking') THEN 'text'
            WHEN part IS NOT NULL AND body IS NULL THEN 'json' ELSE 'markdown' END AS format,
       CASE WHEN kd = 'tool_result' THEN p.output ->> '$'
            WHEN kd = 'compaction' THEN p.message
            ELSE coalesce(body, part::VARCHAR) END AS content,
       CASE WHEN typ = 'function_call' THEN
              json_object('input', coalesce(try_cast(p.arguments AS JSON), to_json(p.arguments)))
            WHEN typ = 'custom_tool_call' THEN json_object('input', p.input)
            WHEN p.phase IS NOT NULL THEN json_object('phase', p.phase) END::VARCHAR AS data,
       NULL::VARCHAR AS cof_doc_id,
       CASE WHEN who = 'agent' THEN source_seq::VARCHAR END AS mid, 'codex' AS runtime
FROM actors
)SQL";

// The agy (Antigravity CLI) front: agy steps to event rows, in the same columns as the other fronts.
// A step is flat, so the front makes the parts of a model step itself. agy writes no tool-call id:
// quackie_stack_lines pairs results with calls by file order (ap), and call_id is <step_index>.<k>.
static const char *EV_AGY_SQL = R"SQL(
WITH ln AS MATERIALIZED (
    SELECT l.filename AS fn, l.session_id AS sid, l.source_seq, l.source_offset, l.j AS raw, l.ap,
           l.j ->> '$.type' AS stype, l.j ->> '$.source' AS ssrc,
           -- cof indexes only the compact file: a full file gets no cof_doc_id
           CASE WHEN NOT ends_with(l.filename, 'transcript_full.jsonl') THEN l.session_id END AS csid
    FROM quackie_stack_lines(src, subagents := subagents, only_rt := 'agy') l
    WHERE l.rt = 'agy' AND l.j IS NOT NULL
), kept AS (
    -- the compact file is the record: a full file gives no events when the compact file of its folder
    -- is in the input too. Here, not in quackie_stack_lines: there it cost every file a second read
    SELECT * FROM ln
    WHERE NOT ends_with(fn, '/.system_generated/logs/transcript_full.jsonl')
       OR regexp_replace(fn, 'transcript_full\.jsonl$', 'transcript.jsonl') NOT IN (SELECT DISTINCT x.fn FROM ln x)
), base AS (
    SELECT *,
           json_object('uuid', raw ->> '$.step_index', 'parentUuid', NULL, 'timestamp', raw ->> '$.created_at',
                       'message', json_object('model', raw ->> '$.model',
                         'usage', json_object('input_tokens', raw -> '$.input_tokens',
                                              'output_tokens', raw -> '$.output_tokens',
                                              'cache_read_input_tokens', raw -> '$.cache_read_tokens',
                                              'cache_creation_input_tokens', NULL))) AS j,
           raw -> '$.status' AS st_, raw -> '$.truncated_fields' AS tf
    FROM kept
), usr AS (
    -- the cleaned request: the inner text of <USER_REQUEST>, else the content without the metadata blocks
    SELECT *, trim(CASE WHEN regexp_matches(coalesce(raw ->> '$.content', ''), '<USER_REQUEST>.*?</USER_REQUEST>', 's')
                        THEN regexp_extract(raw ->> '$.content', '<USER_REQUEST>(.*?)</USER_REQUEST>', 1, 's')
                        ELSE regexp_replace(coalesce(raw ->> '$.content', ''),
                               '<ADDITIONAL_METADATA\b[^>]*>.*?</ADDITIONAL_METADATA>|<USER_SETTINGS_CHANGE\b[^>]*>.*?</USER_SETTINGS_CHANGE>|<SYSTEM_MESSAGE\b[^>]*>.*?</SYSTEM_MESSAGE>',
                               '', 'gs') END, E' \t\r\n') AS req
    FROM base WHERE stype = 'USER_INPUT'
), urec AS (
    -- a request of only <cof-say> blocks is a peer; a USER_IMPLICIT step is the harness
    SELECT *, CASE WHEN ssrc = 'USER_IMPLICIT' THEN 'harness'
                   WHEN req <> '' AND trim(regexp_replace(req, '<cof-say\b[^>]*>.*?</cof-say>', '', 'gs'), E' \t\r\n') = ''
                   THEN 'peer' ELSE 'user' END AS who
    FROM usr
), mrec AS (
    SELECT *,
           trim(coalesce(raw ->> '$.content', ''), E' \t\r\n') AS text_all,
           trim(coalesce(raw ->> '$.thinking', ''), E' \t\r\n') AS think_all,
           json_object('model', raw ->> '$.model', 'input_tokens', raw -> '$.input_tokens',
                       'output_tokens', raw -> '$.output_tokens', 'cache_read_tokens', raw -> '$.cache_read_tokens') AS rj,
           -- the parts, in this order: thinking, content, each tool call; an empty field gives no part
           list_concat(
             CASE WHEN coalesce(raw ->> '$.thinking', '') <> ''
                  THEN [struct_pack(pk := 'thinking', k := NULL::BIGINT, c := raw ->> '$.thinking', a := NULL::JSON, nm := NULL::VARCHAR)] END,
             CASE WHEN coalesce(raw ->> '$.content', '') <> ''
                  THEN [struct_pack(pk := 'message', k := NULL::BIGINT, c := raw ->> '$.content', a := NULL::JSON, nm := NULL::VARCHAR)] END,
             list_transform(CAST(raw -> '$.tool_calls' AS JSON[]), lambda x, k: struct_pack(pk := 'tool_call', k := (k - 1)::BIGINT,
                            c := NULL::VARCHAR, a := x -> '$.args', nm := x ->> '$.name'))) AS parts
    FROM base WHERE stype = 'PLANNER_RESPONSE'
), mpart AS (
    SELECT *, unnest(parts) AS part, generate_subscripts(parts, 1) - 1 AS i FROM mrec
), mdec AS (
    -- input: each string value of args that is JSON text, parsed; args keeps the raw object
    SELECT *, CASE WHEN json_type(part.a) = 'OBJECT' THEN
                map_from_entries(list_transform(map_entries(CAST(part.a AS MAP(VARCHAR, JSON))), lambda e: struct_pack(key := e.key,
                  value := CASE WHEN json_type(e.value) = 'VARCHAR' AND json_valid(e.value ->> '$') THEN (e.value ->> '$')::JSON
                                ELSE e.value END)))::JSON
                ELSE part.a END AS dec
    FROM mpart
), ev AS (
    -- user steps
    SELECT fn, sid, source_seq, source_offset, 0::BIGINT AS source_part, j,
           CASE WHEN who = 'user' THEN 'turn' ELSE 'run' END AS trig,
           who AS actor, 'message' AS kind, NULL::VARCHAR AS tool, NULL::VARCHAR AS call_id, 'markdown' AS format,
           raw ->> '$.content' AS content,
           json_object('status', st_, 'truncated_fields', tf, 'request', req)::VARCHAR AS data,
           CASE WHEN ssrc = 'USER_EXPLICIT' AND req <> '' THEN csid || ':' || source_offset END AS cof_doc_id,
           NULL::VARCHAR AS mid
    FROM urec
    UNION ALL
    -- model steps: thinking, content and tool calls
    SELECT fn, sid, source_seq, source_offset, (i * 1000)::BIGINT, j, NULL, 'agent', part.pk, part.nm,
           CASE WHEN part.pk = 'tool_call' THEN (raw ->> '$.step_index') || '.' || part.k END,
           CASE part.pk WHEN 'message' THEN 'markdown' WHEN 'thinking' THEN 'text' ELSE 'json' END,
           part.c,
           CASE WHEN part.pk = 'tool_call'
                  THEN json_object('input', dec, 'args', part.a, 'record', CASE WHEN i = 0 THEN rj END,
                                   'status', CASE WHEN i = 0 THEN st_ END, 'truncated_fields', CASE WHEN i = 0 THEN tf END)::VARCHAR
                WHEN i = 0 THEN json_object('record', rj, 'status', st_, 'truncated_fields', tf)::VARCHAR END,
           -- cof's agy adapter: content, else thinking; #tu<k> counts tool calls only
           CASE WHEN part.pk = 'message' AND text_all <> '' THEN csid || ':' || source_offset
                WHEN part.pk = 'thinking' AND text_all = '' AND think_all <> '' THEN csid || ':' || source_offset
                WHEN part.pk = 'tool_call'
                     AND (coalesce(part.nm, '') <> ''
                          OR coalesce(part.a::VARCHAR, 'null') NOT IN ('null', '{}', '[]', '""', '0', 'false'))
                  THEN csid || ':' || source_offset || '#tu' || part.k
           END,
           'step-' || source_seq
    FROM mdec
    UNION ALL
    -- tool results: GENERIC steps, and typed steps that pair with a call of their tool. A GENERIC step
    -- is a result also when its file has no pairing (no line starts with {"step_index":)
    SELECT fn, sid, source_seq, source_offset, 0, j, NULL, 'tool', 'tool_result',
           CASE WHEN ap.res THEN ap.tool END, CASE WHEN ap.res THEN ap.cid END, 'text',
           coalesce(raw ->> '$.content', raw ->> '$.error'),
           json_object('status', st_, 'truncated_fields', tf, 'error', raw -> '$.error',
                       'paired', CASE WHEN ap.res AND ap.cid IS NOT NULL THEN 'order' END,
                       'type', CASE WHEN stype <> 'GENERIC' THEN stype END)::VARCHAR,
           CASE WHEN stype = 'GENERIC' AND ssrc = 'MODEL' AND trim(coalesce(raw ->> '$.content', ''), E' \t\r\n') <> ''
                THEN csid || ':' || source_offset END,
           NULL
    FROM base WHERE ap.res OR stype = 'GENERIC'
    UNION ALL
    -- a system message ("not actually sent by the user") opens a run
    SELECT fn, sid, source_seq, source_offset, 0, j, 'run', 'harness', 'message', NULL, NULL, 'markdown', raw ->> '$.content',
           json_object('status', st_, 'truncated_fields', tf)::VARCHAR, NULL, NULL
    FROM base WHERE stype = 'SYSTEM_MESSAGE'
    UNION ALL
    -- a checkpoint is a compaction; its token counts stay in data
    SELECT fn, sid, source_seq, source_offset, 0, j, NULL, 'harness', 'compaction', NULL, NULL, 'markdown', raw ->> '$.content',
           json_object('status', st_, 'truncated_fields', tf, 'input_tokens', raw -> '$.input_tokens',
                       'output_tokens', raw -> '$.output_tokens', 'cache_read_tokens', raw -> '$.cache_read_tokens')::VARCHAR,
           NULL, NULL
    FROM base WHERE stype = 'CHECKPOINT'
    UNION ALL
    -- harness errors
    SELECT fn, sid, source_seq, source_offset, 0, j, NULL, 'harness', 'error', NULL, NULL, 'text',
           coalesce(raw ->> '$.content', raw ->> '$.error'),
           json_object('status', st_, 'error', raw -> '$.error')::VARCHAR, NULL, NULL
    FROM base WHERE stype = 'ERROR_MESSAGE'
)
SELECT ev.*, 'agy' AS runtime FROM ev
)SQL";

// The shared tail of read_session_events and read_opencode_events: usage, seq, turns, runs, the startup
// flag and the event columns. read_session_events keeps the text it had at da740da: test/sql/opencode_guard.test
// compares it with that text. No raw string sits in a #define: a preprocessor may treat a raw string in a macro
// body unlike the compiler does (the c9bda52 read_session rendered differently on windows_amd64), so the
// texts are joined at static initialization instead.
static const char *EVENTS_TAIL = R"SQL(), usage AS (
    -- one row per model message: its last record has the final counts
    SELECT fn, mid, arg_max(j, source_seq) AS lj, min(source_seq * 1000000 + source_part) AS first_key
    FROM ev WHERE mid IS NOT NULL GROUP BY fn, mid
), numbered AS (
    SELECT *, row_number() OVER (PARTITION BY fn ORDER BY source_seq, source_part) AS seq FROM ev
), turned AS (
    SELECT *, count(*) FILTER (trig = 'turn') OVER (PARTITION BY fn ORDER BY seq) AS tn FROM numbered
), ran AS (
    SELECT *, count(*) FILTER (trig = 'run') OVER (PARTITION BY fn, tn ORDER BY seq) AS rn FROM turned
), flagged AS (
    SELECT *, kind IN ('system_prompt', 'skill_list')
              AND row_number() OVER (PARTITION BY fn, kind ORDER BY seq) = 1 AS startup
    FROM ran
)
SELECT f.sid AS session_id, f.runtime, f.seq, f.sid || ':' || f.seq || '#' || f.source_part AS doc_id,
       f.j ->> '$.uuid' AS source_id, f.source_seq, f.source_part, f.source_offset,
       f.j ->> '$.parentUuid' AS parent_source_id, f.j ->> '$.timestamp' AS ts,
       CASE WHEN f.startup OR f.tn = 0 THEN NULL ELSE f.tn END AS turn,
       CASE WHEN f.startup THEN NULL WHEN f.tn = 0 THEN nullif(f.rn, 0) ELSE f.rn END AS run,
       f.trig AS trigger, f.actor, f.kind, f.tool, f.call_id, f.format, f.content, f.data,
       u.lj ->> '$.message.model' AS model,
       try_cast(u.lj ->> '$.message.usage.input_tokens' AS BIGINT) AS tokens_input,
       try_cast(u.lj ->> '$.message.usage.output_tokens' AS BIGINT) AS tokens_output,
       try_cast(u.lj ->> '$.message.usage.cache_read_input_tokens' AS BIGINT) AS tokens_cache_read,
       try_cast(u.lj ->> '$.message.usage.cache_creation_input_tokens' AS BIGINT) AS tokens_cache_write,
       f.cof_doc_id, f.fn AS filename
FROM flagged f
LEFT JOIN usage u ON u.fn = f.fn AND u.mid = f.mid AND u.first_key = f.source_seq * 1000000 + f.source_part
ORDER BY f.fn, f.seq
)SQL";

static const char *EVENTS_HEAD_1 = R"SQL(
WITH files AS (
    -- the runtime of each file; a file that no reader can read raises, before any event is read
    SELECT r.filename AS fn, any_value(r.runtime) AS rt
    FROM read_session_ledger(src, subagents := subagents) r GROUP BY r.filename
), checked AS MATERIALIZED (
    -- MATERIALIZED, and the check in the select list: a filter on rt must not skip the check
    SELECT fn, rt, CASE WHEN runtime NOT IN ('auto', 'claude-code', 'pi', 'agy', 'codex')
                 -- the list names every runtime the check takes: test/sql/detect.test pins it
                 THEN error('quackie_stack: unsupported runtime ' || runtime || ' (runtimes: auto, claude-code, pi, agy, codex)')
               WHEN rt IS NULL
                 THEN )SQL";
// a file that no reader can read: an error for read_session_events, and no events, with no error, for read_session_card,
// which gives that file a row of its own
static const char *EVENTS_NO_RUNTIME_ERROR = R"SQL(error('quackie_stack: no runtime matches ' || fn || ' (runtimes: claude-code, pi, agy, codex)'))SQL";
static const char *EVENTS_NO_RUNTIME_SKIP = "true";
static const char *EVENTS_HEAD_2 = R"SQL(
               WHEN rt NOT IN ('claude-code', 'pi', 'agy', 'codex')
                 THEN error('quackie_stack: unsupported runtime ' || rt || ' (detected in ' || fn || ')')
               WHEN runtime <> 'auto' AND rt <> runtime
                 THEN error('quackie_stack: unsupported runtime ' || runtime || ' for the ' || rt || ' file ' || fn)
               ELSE true END AS ok
    FROM files
), ev AS (
    SELECT c.* FROM quackie_stack_ev_claude_code(src, subagents := subagents) c
    WHERE c.fn IN (SELECT fn FROM checked WHERE ok AND rt = 'claude-code')
    UNION ALL BY NAME
    SELECT p.* FROM quackie_stack_ev_pi(src, subagents := subagents) p
    WHERE p.fn IN (SELECT fn FROM checked WHERE ok AND rt = 'pi')
    UNION ALL BY NAME
    SELECT a.* FROM quackie_stack_ev_agy(src, subagents := subagents) a
    WHERE a.fn IN (SELECT fn FROM checked WHERE ok AND rt = 'agy')
    UNION ALL BY NAME
    SELECT d.* FROM quackie_stack_ev_codex(src, subagents := subagents) d
    WHERE d.fn IN (SELECT fn FROM checked WHERE ok AND rt = 'codex')
    UNION ALL BY NAME
    -- no rows: it makes the check run for every file, also when no front gives a row
    SELECT fn FROM checked WHERE NOT ok
    UNION ALL BY NAME
    -- no rows: an unknown runtime name raises also when the input has no record, so no file to check
    SELECT error('quackie_stack: unsupported runtime ' || runtime || ' (runtimes: auto, claude-code, pi, agy, codex)') AS fn
    WHERE runtime NOT IN ('auto', 'claude-code', 'pi', 'agy', 'codex')
)SQL";
static const std::string EVENTS_SQL =
    std::string(EVENTS_HEAD_1) + EVENTS_NO_RUNTIME_ERROR + EVENTS_HEAD_2 + EVENTS_TAIL;
static const std::string CARD_EVENTS_SQL =
    std::string(EVENTS_HEAD_1) + EVENTS_NO_RUNTIME_SKIP + EVENTS_HEAD_2 + EVENTS_TAIL;

static const char *SESSIONS_SQL = R"SQL(
WITH rl AS MATERIALIZED (
    SELECT * FROM read_session_ledger(src, subagents := subagents)
), r AS (
    -- each record is parsed once, into the fields read below (as in quackie_stack_ev_pi: a path read
    -- per field held a parse of the whole file per field). record stays text for calls
    SELECT rl.filename AS fn, rl.session_id AS sid, rl.runtime AS rt, rl.source_seq, rl.disposition, rl.record_type,
           rl.record,
           CASE WHEN rl.disposition <> 'invalid'
                THEN json_transform(rl.record, '{"name": "VARCHAR", "customTitle": "VARCHAR", "agentName": "VARCHAR",
                         "aiTitle": "VARCHAR", "parentSession": "VARCHAR", "created_at": "VARCHAR",
                         "timestamp": "VARCHAR", "cwd": "VARCHAR", "gitBranch": "VARCHAR"}') END AS j
    FROM rl
), s AS (
    SELECT fn, sid, any_value(rt) AS rt,
           CASE WHEN any_value(rt) = 'pi'
                THEN arg_max(nullif(trim(j.name), ''), source_seq) FILTER (record_type = 'session_info')
                ELSE
           coalesce(arg_max(coalesce(j.customTitle, j.agentName), source_seq)
                      FILTER (record_type IN ('custom-title', 'agent-name')),
                    arg_max(j.aiTitle, source_seq) FILTER (record_type = 'ai-title')) END AS title,
           -- a pi fork names its parent file in the header
           arg_min(j.parentSession, source_seq) FILTER (rt = 'pi' AND record_type = 'session') AS parent_file,
           -- agy steps have created_at, not timestamp
           min(CASE WHEN rt = 'agy' THEN j.created_at ELSE j.timestamp END) AS started_at,
           max(CASE WHEN rt = 'agy' THEN j.created_at ELSE j.timestamp END) AS ended_at,
           arg_min(CASE WHEN rt = 'codex' AND record_type = 'session_meta' THEN record ->> '$.payload.cwd'
                        ELSE j.cwd END, source_seq) AS cwd,
           arg_max(CASE WHEN rt = 'codex' AND record_type = 'session_meta' THEN record ->> '$.payload.git.branch'
                        ELSE j.gitBranch END, source_seq) AS git_branch,
           count(*) FILTER (disposition = 'unknown') AS unknown_records,
           count(*) FILTER (disposition = 'invalid') AS invalid_records
    FROM r GROUP BY fn, sid
), meta AS (
    -- the [n] makes a literal path a glob, so a missing file gives no rows
    SELECT regexp_replace(m.filename, '\.meta\.json$', '.jsonl') AS fn, m.content::JSON AS mj
    FROM read_text(CASE WHEN typeof(src) = 'VARCHAR'
                        THEN [regexp_replace(src::VARCHAR, '\.jsonl$', '.meta.jso[n]')]
                        ELSE list_transform(TRY_CAST(src AS VARCHAR[]), lambda p: regexp_replace(p, '\.jsonl$', '.meta.jso[n]')) END) m
    WHERE subagents AND ends_with(m.filename, '.meta.json')
), calls AS (
    SELECT call_id, min(sid) AS sid FROM (
        -- only a subagent with a .meta.json file looks its call up: no other input parses the content
        SELECT sid, unnest(list_transform(
                   list_filter(CAST(record::JSON -> '$.message.content' AS JSON[]), lambda p: p ->> '$.type' = 'tool_use'),
                   lambda p: p ->> '$.id')) AS call_id
        FROM r WHERE record_type = 'assistant' AND j IS NOT NULL AND EXISTS (SELECT 1 FROM meta)
                 AND json_type(record, '$.message.content') = 'ARRAY'
    ) GROUP BY call_id
)
SELECT s.sid AS session_id, s.rt AS runtime,
       coalesce(s.title, m.mj ->> '$.description') AS title,
       CASE WHEN s.parent_file IS NOT NULL THEN regexp_extract(parse_filename(s.parent_file, true), '[^_]*$')
            WHEN contains(s.fn, '/subagents/')
            THEN coalesce(c.sid, regexp_extract(s.fn, '([^/]+)/subagents/', 1)) END AS parent_session_id,
       m.mj ->> '$.toolUseId' AS parent_call_id,
       coalesce(m.mj ->> '$.agentType', CASE WHEN s.parent_file IS NOT NULL THEN 'fork' END) AS agent_type,
       s.started_at, s.ended_at, s.cwd, s.git_branch, s.unknown_records, s.invalid_records, s.fn AS filename
FROM s
LEFT JOIN meta m ON m.fn = s.fn
LEFT JOIN calls c ON c.call_id = m.mj ->> '$.toolUseId'
-- agy: a full file is not a session of its own when the compact file of its folder is in the input
WHERE NOT (s.rt = 'agy' AND ends_with(s.fn, '/.system_generated/logs/transcript_full.jsonl')
           AND regexp_replace(s.fn, 'transcript_full\.jsonl$', 'transcript.jsonl') IN (SELECT y.fn FROM s y))
ORDER BY s.fn
)SQL";

// The open tool calls, by the rule of cof's _open_calls: a call is open until a result with its id, or a
// turn end, comes after it (a crashed call never gets a result). The turn ends are cof's turn_end of each
// runtime: Claude Code stop_reason end_turn, pi stopReason stop, agy a model message (agy writes no stop
// marker); none counts when its record also has a call. cof does not count a sidechain record of a main
// file, or a server_tool_use: the events do not carry those two facts, so skip reads them from the ledger.
static const char *PENDING_SQL = R"SQL(
WITH skip AS (
    SELECT l.filename AS fn, l.source_seq,
           coalesce(l.record::JSON ->> '$.isSidechain' = 'true', false) AND NOT contains(l.filename, '/subagents/') AS side,
           l.record::JSON AS j
    FROM read_session_ledger(src, subagents := subagents) l
    WHERE l.runtime = 'claude-code' AND l.disposition = 'emitted'
), e AS MATERIALIZED (
    SELECT x.*, x.filename AS fn,
           x.kind = 'tool_call' AND coalesce(json_extract_string(k.j, '$.message.content[' || (x.source_part // 1000) || '].type')
                                            = 'server_tool_use', false) AS is_server
    FROM read_session_events(src, runtime := runtime, subagents := subagents) x
    LEFT JOIN skip k ON k.fn = x.filename AND k.source_seq = x.source_seq
    WHERE NOT coalesce(k.side, false)
), ends AS (
    SELECT t.fn, t.seq FROM e t
    WHERE t.actor = 'agent'
      AND CASE t.runtime WHEN 'claude-code' THEN t.data::JSON ->> '$.record.stop_reason' = 'end_turn'
                         WHEN 'pi' THEN t.data::JSON ->> '$.record.stop_reason' = 'stop'
                         WHEN 'codex' THEN t.data::JSON ->> '$.phase' = 'final_answer'
                         WHEN 'agy' THEN t.kind = 'message' END
      AND NOT EXISTS (SELECT 1 FROM e c WHERE c.fn = t.fn AND c.source_seq = t.source_seq AND c.kind = 'tool_call')
)
SELECT c.session_id, c.runtime, c.call_id, c.tool, c.data::JSON -> '$.input' AS input, c.ts, c.turn, c.seq
FROM e c
WHERE c.kind = 'tool_call' AND NOT c.is_server AND c.call_id <> ''
  AND NOT EXISTS (SELECT 1 FROM e r WHERE r.fn = c.fn AND r.kind = 'tool_result' AND r.call_id = c.call_id AND r.seq > c.seq)
  AND NOT EXISTS (SELECT 1 FROM ends t WHERE t.fn = c.fn AND t.seq > c.seq)
ORDER BY c.fn, c.seq
)SQL";

// A file that no reader recognises (no JSON object, or only unknown records) has a row of its own, with runtime NULL and
// end_state unreadable; it does not stop the other rows. A file of zero bytes has a row and is empty.
// One row per top-level session (a session id with no '/'), from one pass over read_session_events, one over
// read_session_list and one over the ledger of the main files. A sub-agent counts in its parent: its tool calls, files, commands, git and errors are in the
// parent's columns; its tokens are tokens_subagents; the turns, the times and the ending are of the main file only.
// The text kept is title, first_request (200 characters) and, per Bash call, the first word of the command. Title and
// first_request go through quackie_stack_redact: a word that looks like a secret becomes [redacted]. No other command,
// tool output or message text is a column: e keeps a result's first 2000 characters only to find a commit or a pull
// request in it, and the first 1000 characters of a user message only to find the first request.
static const char *CARD_SQL = R"SQL(
WITH lg AS MATERIALIZED (
    -- one pass over the ledger of the main files: the names of the title, the first branch, and the sidechain
    -- records (read_session_pending does not count those of a main file either)
    SELECT l.session_id AS sid, l.filename AS fn, l.source_seq, l.record_type,
           CASE WHEN l.runtime = 'codex' AND l.record_type = 'session_meta' THEN l.record ->> '$.payload.git.branch'
                WHEN contains(l.record, '"gitBranch"') THEN regexp_extract(l.record, '"gitBranch"\s*:\s*"([^"]*)"', 1) END AS branch,
           -- the parse only for a record that is emitted and names isSidechain true: a cut line is not JSON
           coalesce(CASE WHEN l.runtime = 'claude-code' AND l.disposition = 'emitted' AND regexp_matches(l.record, '"isSidechain"\s*:\s*true')
                         THEN l.record::JSON ->> '$.isSidechain' = 'true' END, false) AS side
    FROM read_session_ledger(src, subagents := false) l
), e AS MATERIALIZED (
    SELECT split_part(x.session_id, '/', 1) AS sid, contains(x.session_id, '/') AS is_sub, x.filename AS fn,
           x.source_seq, x.seq, x.actor, x.kind, x.format, x.tool, x.call_id, x.model,
           x.tokens_input, x.tokens_output, x.tokens_cache_read, x.tokens_cache_write,
           try_cast(x.ts AS TIMESTAMP) AS t,
           -- a hook error (its data names the hook); an API error or a pi abort has no hook
           CASE WHEN x.kind = 'error' THEN contains(x.data, '"hookName"') END AS is_hook,
           CASE WHEN x.kind = 'tool_call' THEN x.data::JSON -> '$.input' END AS inp,
           CASE WHEN x.kind = 'tool_result'
                THEN coalesce(json_extract_string(x.data, '$.is_error') = 'true'
                              OR json_extract_string(x.data, '$.error') IS NOT NULL, false) END AS is_err,
           CASE WHEN x.kind = 'tool_result' THEN left(x.content, 2000)
                WHEN x.actor = 'user' AND x.kind = 'message' THEN left(x.content, 1000)
                -- the start of a harness note: the note [Request interrupted ...] is how the harness records a stop by the user
                WHEN x.actor = 'harness' AND x.kind = 'message' THEN left(x.content, 40) END AS c
    FROM quackie_stack_card_events(quackie_stack_card_src(src), runtime := runtime, subagents := true) x
    WHERE NOT EXISTS (SELECT 1 FROM lg WHERE lg.side AND lg.fn = x.filename AND lg.source_seq = x.source_seq)
), f AS MATERIALIZED (
    SELECT e.*,
           lower(e.tool) IN ('bash', 'run_command', 'exec_command') AS is_bash,
           CASE WHEN lower(e.tool) = 'read' THEN 'r' WHEN lower(e.tool) IN ('edit', 'write', 'multiedit', 'notebookedit') THEN 'w' END AS fkind,
           coalesce(e.inp ->> '$.file_path', e.inp ->> '$.path', e.inp ->> '$.notebook_path') AS fpath,
           trim(coalesce(e.inp ->> '$.command', e.inp ->> '$.cmd')) AS cmd
    FROM e
), cmds AS (
    SELECT sid, fn, call_id, seq, cmd,
           -- the first word after the leading NAME=value words (a value may be quoted or escaped; one with $, a backtick or
           -- a parenthesis is not parsed, so its text stays in w0 and the word is other); w0 is the raw word
           regexp_extract(regexp_replace(cmd, '^(\w+=(?:"(?:[^"\\$`]|\\.)*"|''[^'']*''|\\.|[^\s"''\\$`()])*\s+)+', '', 's'), '^(\S+)', 1) AS w0,
           regexp_matches(cmd, '\bgit\s+(-C\s+\S+\s+)?commit\b') AS is_commit,
           regexp_matches(cmd, '\bgh\s+pr\s+(create|merge)\b') AS is_pr
    FROM f WHERE is_bash AND kind = 'tool_call' AND cmd IS NOT NULL
), heads AS (
    -- a word with an equals sign, a quote, a backslash or a dollar sign (a secret may be in it), or a word that
    -- quackie_stack_redact changes (a token typed as the command), is 'other', before its directory is dropped
    SELECT sid, histogram(CASE WHEN regexp_matches(w0, '^[A-Za-z0-9_.+/-]+$') AND quackie_stack_redact(w0) = w0
                                    AND length(regexp_replace(w0, '^.*/', '')) BETWEEN 1 AND 40
                               THEN regexp_replace(w0, '^.*/', '') ELSE 'other' END) AS command_heads
    FROM cmds GROUP BY sid
), gm AS (
    SELECT c.sid, c.is_commit, c.is_pr,
           regexp_extract(r.c, '\[([^\]\s]+)(?: \(root-commit\))? ([0-9a-f]{7,40})\]', ['branch', 'sha']) AS m,
           regexp_extract(r.c, 'github\.com/([^/\s]+/[^/\s]+)/pull/([0-9]+)', ['repo', 'num']) AS p
    FROM cmds c
    JOIN f r ON r.fn = c.fn AND r.kind = 'tool_result' AND r.call_id = c.call_id AND NOT r.is_err
    WHERE c.is_commit OR c.is_pr
), gits AS (
    SELECT sid,
           list(DISTINCT {'sha7': left(m.sha, 7), 'branch': m.branch}) FILTER (is_commit AND m.sha <> '') AS commits,
           list(DISTINCT {'number': try_cast(p.num AS BIGINT), 'repo': p.repo}) FILTER (is_pr AND p.num <> '') AS prs
    FROM gm GROUP BY sid
), files AS (
    SELECT sid,
           list(DISTINCT fpath ORDER BY fpath) FILTER (fkind = 'r' AND fpath IS NOT NULL) AS rd,
           list(DISTINCT fpath ORDER BY fpath) FILTER (fkind = 'w' AND fpath IS NOT NULL) AS wr
    FROM f WHERE kind = 'tool_call' GROUP BY sid
), tools AS (
    SELECT sid, histogram(tool) FILTER (kind = 'tool_call' AND tool IS NOT NULL) AS tool_counts,
           count(*) FILTER (kind = 'tool_result' AND is_err) AS tool_errors,
           count(*) FILTER (kind = 'error') AS harness_errors,
           count(*) FILTER (is_bash AND kind = 'tool_call') AS bash_calls,
           list({'seq': seq, 'tool': tool} ORDER BY seq) FILTER (kind = 'tool_result' AND is_err AND NOT is_sub) AS error_calls
    FROM f GROUP BY sid
), gaps AS (
    SELECT sid, epoch_ms(t) - epoch_ms(lag(t) OVER (PARTITION BY fn ORDER BY seq)) AS gap
    FROM f WHERE NOT is_sub AND t IS NOT NULL
), act AS (
    SELECT sid, sum(gap) FILTER (gap >= 0 AND gap < 300000) AS active_ms FROM gaps GROUP BY sid
), opn AS (
    -- the last call of the main file that no later result answers
    SELECT c.sid, max(c.seq) AS open_seq, arg_max(c.tool, c.seq) AS open_tool
    FROM f c
    WHERE c.kind = 'tool_call' AND NOT c.is_sub AND c.call_id IS NOT NULL
      AND NOT EXISTS (SELECT 1 FROM f r WHERE r.fn = c.fn AND r.kind = 'tool_result' AND r.call_id = c.call_id AND r.seq > c.seq)
    GROUP BY c.sid
), main AS (
    SELECT sid, count(*) AS events,
           -- a message is a line of the log; an event is a part of it (a text, an image)
           count(DISTINCT source_seq) FILTER (actor = 'user' AND kind = 'message') AS turns_user,
           count(DISTINCT source_seq) FILTER (actor = 'agent' AND kind = 'message') AS turns_agent,
           count(*) FILTER (kind = 'compaction') AS compactions,
           max(seq) AS last_seq,
           -- the last event that says how the log ended: not thinking, startup records, harness notes or hook errors
           arg_max(actor, seq) FILTER (kind NOT IN ('thinking', 'system_prompt', 'skill_list')
                                       AND NOT (actor = 'harness' AND kind = 'message') AND NOT coalesce(is_hook, false)) AS last_actor,
           arg_max(kind, seq) FILTER (kind NOT IN ('thinking', 'system_prompt', 'skill_list')
                                      AND NOT (actor = 'harness' AND kind = 'message') AND NOT coalesce(is_hook, false)) AS last_kind,
           max(seq) FILTER (kind = 'tool_result') AS result_seq,
           max(seq) FILTER (actor = 'harness' AND kind = 'message' AND starts_with(c, '[Request interrupted')) AS intr_seq,
           arg_max(is_err, seq) FILTER (kind = 'tool_result') AS result_err,
           coalesce(max(seq) FILTER (kind = 'message' AND actor IN ('user', 'agent', 'peer')), 0) AS msg_seq,
           min(t) AS first_t, max(t) AS last_t,
           sum(tokens_input) AS tokens_in, sum(tokens_output) AS tokens_out,
           sum(tokens_cache_read) AS tokens_cache_read, sum(tokens_cache_write) AS tokens_cache_write,
           list(DISTINCT model ORDER BY model) FILTER (model IS NOT NULL) AS models,
           -- the first text part: format json is an image or another part that is not text
           arg_min(c, seq) FILTER (actor = 'user' AND kind = 'message' AND format IS DISTINCT FROM 'json'
                                   AND trim(coalesce(c, '')) <> '') AS first_request
    FROM f WHERE NOT is_sub GROUP BY sid
), subs AS (
    SELECT sid, sum(coalesce(tokens_input, 0) + coalesce(tokens_output, 0)) AS tokens_subagents
    FROM f WHERE is_sub GROUP BY sid
), named AS (
    -- how read_session_list found the title, and the branch of the first record that has one
    SELECT l.sid,
           arg_max(l.record_type, l.source_seq) FILTER (l.record_type IN ('custom-title', 'agent-name')) AS last_name,
           count(*) FILTER (l.record_type = 'ai-title') > 0 AS has_ai,
           count(*) FILTER (l.record_type = 'session_info') > 0 AS has_info,
           arg_min(l.branch, l.source_seq) FILTER (l.branch IS NOT NULL) AS branch_first
    FROM lg l GROUP BY l.sid
), sl AS MATERIALIZED (
    -- read once: the sessions, and the count of the sub-agents of each
    SELECT * FROM read_session_list(quackie_stack_card_src(src), subagents := true)
), top AS (
    SELECT l.*, coalesce(c.n, 0) AS subagents, false AS zero_file
    FROM sl l
    LEFT JOIN (SELECT split_part(session_id, '/', 1) AS sid, count(*) AS n FROM sl WHERE contains(session_id, '/') GROUP BY 1) c
           ON c.sid = l.session_id
    WHERE NOT contains(l.session_id, '/')
    UNION ALL BY NAME
    -- a file of zero bytes has no line, so the list has no row for it
    SELECT parse_filename(z.filename, true) AS session_id, 0 AS subagents, 0 AS unknown_records, 0 AS invalid_records,
           true AS zero_file, z.filename
    FROM read_text(quackie_stack_card_src(src)) z
    WHERE z.size = 0 AND NOT contains(z.filename, '/subagents/')
)
SELECT t.session_id, t.runtime, t.filename AS path,
       quackie_stack_redact(t.title) AS title,
       CASE WHEN t.title IS NULL THEN NULL
            WHEN n.last_name = 'custom-title' THEN 'custom' WHEN n.last_name = 'agent-name' THEN 'agent_name'
            WHEN n.has_ai THEN 'ai' WHEN n.has_info THEN 'session_info' ELSE 'description' END AS title_source,
       t.cwd, nullif(n.branch_first, '') AS git_branch_first, t.git_branch AS git_branch_last,
       t.started_at, t.ended_at,
       epoch_ms(try_cast(t.ended_at AS TIMESTAMP)) - epoch_ms(try_cast(t.started_at AS TIMESTAMP)) AS duration_ms,
       a.active_ms,
       coalesce(m.turns_user, 0) AS turns_user, coalesce(m.turns_agent, 0) AS turns_agent,
       coalesce(m.events, 0) AS events, coalesce(m.compactions, 0) AS compactions, t.subagents,
       m.tokens_in, m.tokens_out, m.tokens_cache_read, m.tokens_cache_write, coalesce(s.tokens_subagents, 0) AS tokens_subagents,
       coalesce(m.models, []) AS models,
       coalesce(k.tool_counts, MAP {}) AS tool_counts, coalesce(k.tool_errors, 0) AS tool_errors,
       coalesce(fi.rd[1:200], []) AS files_read, coalesce(fi.wr[1:200], []) AS files_written,
       greatest(len(coalesce(fi.rd, [])) - 200, 0) + greatest(len(coalesce(fi.wr, [])) - 200, 0) AS files_more,
       coalesce(k.bash_calls, 0) AS bash_calls, coalesce(h.command_heads, MAP {}) AS command_heads,
       coalesce(g.commits, []) AS commits, coalesce(g.prs, []) AS prs,
       coalesce(k.error_calls[1:200], []) AS error_calls, coalesce(k.harness_errors, 0) AS harness_errors,
       CASE -- no reader recognises the file (the runtime is NULL): the other columns of its row are empty
            WHEN t.runtime IS NULL AND NOT t.zero_file THEN 'unreadable'
            WHEN coalesce(m.events, 0) = 0 THEN 'empty'
            -- before error: a call that is open after an error result (a retry) is the state of the log
            WHEN o.open_seq > m.msg_seq THEN 'interrupted'
            WHEN coalesce(m.result_err, false) AND m.result_seq > m.msg_seq
                 -- the user stopped the call (a rejected tool use, a permission denial): not a failure of the session
                 AND NOT coalesce(m.intr_seq > m.result_seq, false) THEN 'error'
            WHEN m.last_kind = 'tool_result' THEN 'interrupted'
            WHEN m.last_kind = 'message' AND m.last_actor = 'agent' THEN 'waiting_user'
            WHEN m.last_kind = 'message' AND m.last_actor IN ('user', 'peer') THEN 'unanswered'
            WHEN m.last_kind = 'compaction' THEN 'compacted'
            ELSE 'other' END AS end_state,
       m.last_seq, CASE WHEN o.open_seq > m.msg_seq THEN o.open_tool END AS open_call,
       left(quackie_stack_redact(m.first_request), 200) AS first_request,
       t.invalid_records = 0 AS complete
FROM top t
LEFT JOIN main m ON m.sid = t.session_id
LEFT JOIN subs s ON s.sid = t.session_id
LEFT JOIN tools k ON k.sid = t.session_id
LEFT JOIN files fi ON fi.sid = t.session_id
LEFT JOIN heads h ON h.sid = t.session_id
LEFT JOIN gits g ON g.sid = t.session_id
LEFT JOIN act a ON a.sid = t.session_id
LEFT JOIN opn o ON o.sid = t.session_id
LEFT JOIN named n ON n.sid = t.session_id
ORDER BY t.filename
)SQL";

// read_session and read_opencode_session: one text in three parts, joined around the two entries it reads
static const char *BLOCKS_HEAD = R"SQL(
WITH e AS MATERIALIZED (
    SELECT x.* EXCLUDE (filename), x.filename AS fn
    FROM )SQL";
static const char *BLOCKS_MID = R"SQL( x
), sess AS (
    SELECT y.* EXCLUDE (filename), y.filename AS fn
    FROM )SQL";
static const char *BLOCKS_TAIL = R"SQL( y
    WHERE y.filename IN (SELECT e.fn FROM e)
), opener AS (
    SELECT fn, turn, min(source_seq) AS source_seq FROM e WHERE trigger = 'turn' AND turn IS NOT NULL GROUP BY fn, turn
), flag AS (
    SELECT e.*,
           coalesce(e.source_seq = o.source_seq AND e.actor = 'user' AND e.kind = 'message', false) AS is_opener
    FROM e LEFT JOIN opener o ON o.fn = e.fn AND o.turn = e.turn
), place AS (
    -- p is the sort key of a block in the tree, lv its level
    SELECT *,
           CASE WHEN turn IS NULL AND run IS NULL THEN [2, seq]
                WHEN turn IS NULL THEN [3, run, 1, seq]
                WHEN is_opener THEN [4, turn, 1, seq]
                WHEN run = 0 THEN [4, turn, 2, 1, seq]
                ELSE [4, turn, 3, run, 1, seq] END AS p,
           CASE WHEN turn IS NULL OR is_opener THEN 2 ELSE 3 END AS lv
    FROM flag
), calls AS (
    SELECT * FROM place WHERE kind = 'tool_call' AND call_id IS NOT NULL
    QUALIFY row_number() OVER (PARTITION BY fn, call_id ORDER BY seq) = 1
), car AS MATERIALIZED (
    -- a result sits under its call when both are in the same segment
    SELECT x.* EXCLUDE (p, lv),
           CASE WHEN c.seq IS NOT NULL THEN list_concat(c.p, [2, x.seq]) ELSE x.p END AS p,
           CASE WHEN c.seq IS NOT NULL THEN c.lv + 1 ELSE x.lv END AS lv,
           x.kind = 'tool_result' AND c.seq IS NULL AS late,
           coalesce(x.kind = 'message' AND x.format = 'markdown' AND trim(x.content, E' \t\r\n') <> ''
                    AND (list_contains(parse_messages, x.actor) OR list_contains(parse_messages, 'all')), false) AS parsed
    FROM place x
    LEFT JOIN calls c ON x.kind = 'tool_result' AND c.fn = x.fn AND c.call_id = x.call_id
         AND c.turn IS NOT DISTINCT FROM x.turn AND c.run IS NOT DISTINCT FROM x.run AND c.seq < x.seq
), carriers AS (
    -- exactly one block per event holds every event column
    SELECT fn,
           CASE WHEN late OR kind = 'compaction' THEN list_append(p, 1) ELSE p END AS k,
           CASE WHEN kind = 'message' AND actor = 'agent' THEN CASE WHEN parsed THEN 'div' ELSE 'paragraph' END
                WHEN kind IN ('message', 'compaction') THEN 'blockquote'
                WHEN kind = 'tool_call' THEN 'section' WHEN kind = 'tool_result' THEN 'code'
                WHEN kind = 'skill_list' THEN 'list' ELSE 'paragraph' END AS element_type,
           CASE WHEN NOT (parsed OR kind = 'skill_list') THEN content END AS content,
           lv + late::INT AS level,
           'text' AS encoding,
           map_from_entries(list_filter([
             {'k': 'event', 'v': kind}, {'k': 'seq', 'v': seq::VARCHAR}, {'k': 'source_id', 'v': source_id},
             {'k': 'source_seq', 'v': source_seq::VARCHAR}, {'k': 'source_part', 'v': source_part::VARCHAR},
             {'k': 'source_offset', 'v': source_offset::VARCHAR}, {'k': 'parent_source_id', 'v': parent_source_id},
             {'k': 'ts', 'v': ts}, {'k': 'trigger', 'v': trigger}, {'k': 'actor', 'v': actor}, {'k': 'tool', 'v': tool},
             {'k': 'call_id', 'v': call_id}, {'k': 'format', 'v': format}, {'k': 'data', 'v': data},
             {'k': 'model', 'v': model}, {'k': 'tokens_input', 'v': tokens_input::VARCHAR},
             {'k': 'tokens_output', 'v': tokens_output::VARCHAR}, {'k': 'tokens_cache_read', 'v': tokens_cache_read::VARCHAR},
             {'k': 'tokens_cache_write', 'v': tokens_cache_write::VARCHAR}, {'k': 'cof_doc_id', 'v': cof_doc_id},
             {'k': 'role', 'v': CASE WHEN kind IN ('tool_call', 'tool_result', 'thinking', 'compaction', 'system_prompt') THEN kind
                                     WHEN kind = 'error' THEN 'harness_error'
                                     WHEN kind = 'skill_list' THEN 'skills' END},
             {'k': 'speaker', 'v': CASE WHEN kind = 'message' AND actor <> 'agent' THEN actor END},
             {'k': 'source_text', 'v': CASE WHEN parsed OR kind = 'skill_list' THEN content END}
           ], lambda a: a.v IS NOT NULL)) AS attributes
    FROM car
), params AS (
    SELECT fn, p, lv, map_entries((data::JSON -> '$.input')::MAP(VARCHAR, JSON)) AS kv
    FROM car WHERE kind = 'tool_call' AND json_type(data::JSON, '$.input') = 'OBJECT'
         AND len(json_keys(data::JSON, '$.input')) > 0
), par AS (
    SELECT fn, p, lv, n, entry.key AS key,
           CASE WHEN json_type(entry.value) = 'VARCHAR' THEN entry.value ->> '$' ELSE entry.value::VARCHAR END AS s
    FROM (SELECT fn, p, lv, unnest(kv) AS entry, generate_subscripts(kv, 1) AS n FROM params)
), skills AS (
    SELECT fn, p, lv, rtrim(item, E'\n') AS item, n
    FROM (SELECT fn, p, lv, unnest(l[2:]) AS item, generate_subscripts(l[2:], 1) AS n
          FROM (SELECT fn, p, lv, string_split(chr(10) || content, chr(10) || '- ') AS l FROM car WHERE kind = 'skill_list'))
), pm AS (
    SELECT fn, p, lv, seq, u.element_order AS o, u.kind AS kd, u.element_type AS t, u.level AS l, u.content AS c,
           u.attributes AS a, u.encoding AS enc
    FROM (SELECT fn, p, lv, seq, unnest(parse_markdown_to_duck_blocks(content)) AS u FROM car WHERE parsed)
), pg AS (
    SELECT *, sum((kd = 'block')::INT) OVER (PARTITION BY fn, p ORDER BY o) AS bi FROM pm
), pw AS (
    SELECT *, max(CASE WHEN kd = 'block' THEN l END) OVER (PARTITION BY fn, p, bi) AS bl FROM pg
), pf AS (
    -- block level only: inline rows fold back into their block as markdown
    SELECT fn, p, lv, seq, bi, any_value(t) FILTER (kd = 'block') AS t, any_value(bl) AS l,
           any_value(c) FILTER (kd = 'block') AS c, any_value(a) FILTER (kd = 'block') AS a,
           any_value(enc) FILTER (kd = 'block') AS enc, count(*) - 1 AS ni,
           rtrim(duck_blocks_to_md(list(struct_pack(kind := kd, element_type := t, "content" := c,
                 "level" := (CASE WHEN kd = 'block' THEN 1 ELSE l - bl + 1 END)::INT, "encoding" := enc,
                 attributes := a, element_order := o) ORDER BY o)), E'\n') AS folded
    FROM pw GROUP BY fn, p, lv, seq, bi
), pmin AS (
    SELECT fn, p, min(try_cast(a['heading_level'] AS INT)) AS mh FROM pf WHERE t = 'heading' GROUP BY fn, p
), segs AS (
    SELECT DISTINCT fn, turn, run FROM car WHERE run IS NOT NULL AND NOT is_opener
), turns AS (
    SELECT fn, turn, coalesce(
             left(trim(split_part(trim(min(content) FILTER (trigger = 'turn' AND format = 'markdown'), E' \t\r\n'), chr(10), 1)), 50),
             'turn') AS title
    FROM e WHERE turn IS NOT NULL GROUP BY fn, turn
), b(fn, k, element_type, content, level, encoding, attributes) AS (
    SELECT * FROM carriers
    UNION ALL
    SELECT fn, list_append(p, 0), 'page_break', NULL, lv, 'text', MAP {'trigger': 'compaction', 'derived': 'true'}
    FROM car WHERE kind = 'compaction'
    UNION ALL
    SELECT fn, p, 'section', NULL, lv, 'text', MAP {'role': 'tool_result_late', 'derived': 'true'} FROM car WHERE late
    UNION ALL
    SELECT fn, list_append(p, 0), 'heading', coalesce(tool, 'tool') || ' result', lv + 1, 'text',
           MAP {'heading_level': '4', 'id': 'result-' || seq, 'derived': 'true'} FROM car WHERE late
    UNION ALL
    SELECT fn, list_append(p, 0), 'heading',
           coalesce(tool, 'tool') || coalesce(' · ' || left(trim(split_part(coalesce(
               data::JSON ->> '$.input.description',
               nullif(regexp_extract(coalesce(data::JSON ->> '$.input.file_path', data::JSON ->> '$.input.path'), '[^/]+$'), ''),
               data::JSON ->> '$.input.skill', data::JSON ->> '$.input.to', data::JSON ->> '$.input.command'), chr(10), 1)), 50), ''),
           lv + 1, 'text', MAP {'heading_level': '4', 'id': 'call-' || seq, 'derived': 'true'}
    FROM car WHERE kind = 'tool_call'
    UNION ALL
    SELECT fn, list_append(p, 1), 'list', NULL, lv + 1, 'text',
           MAP {'list_type': 'definition', 'role': 'parameters', 'derived': 'true'} FROM params
    UNION ALL
    SELECT fn, list_concat(p, [1, n, 0]), 'list_item', key, lv + 2, 'text', MAP {'role': 'term', 'derived': 'true'} FROM par
    UNION ALL
    SELECT fn, list_concat(p, [1, n, 1]), 'list_item',
           CASE WHEN length(s) <= 80 AND NOT contains(s, chr(10)) THEN s END, lv + 2, 'text',
           MAP {'role': 'definition', 'derived': 'true'} FROM par
    UNION ALL
    SELECT fn, list_concat(p, [1, n, 1, 0]), 'code', s, lv + 3, 'text', MAP {'derived': 'true'}
    FROM par WHERE NOT (length(s) <= 80 AND NOT contains(s, chr(10)))
    UNION ALL
    SELECT fn, list_append(p, n), 'list_item', item, lv + 1, 'text',
           MAP {'name': regexp_extract(item, '^(\S+?):?(\s|$)', 1), 'derived': 'true'} FROM skills
    UNION ALL
    SELECT f.fn, list_append(f.p, f.bi::BIGINT), f.t,
           CASE WHEN f.ni = 0 THEN f.c
                WHEN f.t = 'heading' THEN regexp_replace(f.folded, '^#+ +', '')
                WHEN f.t = 'list_item' THEN regexp_replace(f.folded, '^\s*([-*+]|\d+[.)]) +', '')
                ELSE f.folded END,
           f.lv + f.l,
           CASE WHEN f.ni > 0 AND f.t <> 'heading' THEN 'markdown' ELSE coalesce(f.enc, 'text') END,
           map_concat(coalesce(f.a, MAP {}),
               CASE WHEN f.t = 'heading' THEN MAP {'heading_level': least(4 + try_cast(f.a['heading_level'] AS INT) - m.mh, 6)::VARCHAR,
                                                   'id': 'h-' || f.seq || '-' || f.bi} ELSE MAP {} END,
               MAP {'derived': 'true'})
    FROM pf f LEFT JOIN pmin m ON m.fn = f.fn AND m.p = f.p
    UNION ALL
    SELECT fn, [0], 'document', NULL, 0, 'text', map_from_entries(list_filter([
             {'k': 'session_id', 'v': session_id}, {'k': 'runtime', 'v': sess.runtime}, {'k': 'title', 'v': title},
             {'k': 'parent_session_id', 'v': parent_session_id}, {'k': 'parent_call_id', 'v': parent_call_id},
             {'k': 'agent_type', 'v': agent_type}, {'k': 'cwd', 'v': cwd}, {'k': 'git_branch', 'v': git_branch}
           ], lambda a: a.v IS NOT NULL))
    FROM sess
    UNION ALL
    SELECT fn, [0, 1], 'page_break', NULL, 1, 'text', MAP {'trigger': 'start', 'derived': 'true'} FROM sess
    UNION ALL
    SELECT fn, [1], 'heading', coalesce(title, coalesce(sess.runtime, 'unknown') || ' session'), 1, 'text',
           MAP {'heading_level': '1', 'id': 'session', 'derived': 'true'} FROM sess
    UNION ALL
    SELECT DISTINCT fn, [2], 'section', NULL, 1, 'text', MAP {'role': 'startup', 'derived': 'true'}
    FROM car WHERE turn IS NULL AND run IS NULL
    UNION ALL
    SELECT DISTINCT fn, [2, 0], 'heading', 'Startup', 2, 'text', MAP {'heading_level': '2', 'id': 'startup', 'derived': 'true'}
    FROM car WHERE turn IS NULL AND run IS NULL
    UNION ALL
    SELECT fn, [4, turn], 'section', NULL, 1, 'text',
           MAP {'role': 'turn', 'id': 't' || turn, 'turn': turn::VARCHAR, 'derived': 'true'} FROM turns
    UNION ALL
    SELECT fn, [4, turn, 0], 'heading', title, 2, 'text',
           MAP {'heading_level': '2', 'id': 't' || turn || '-h', 'derived': 'true'} FROM turns
    UNION ALL
    -- the response of a turn, and runs inside a turn or before the first turn
    SELECT fn, CASE WHEN turn IS NULL THEN [3, run] WHEN run = 0 THEN [4, turn, 2] ELSE [4, turn, 3, run] END,
           'section', NULL, CASE WHEN turn IS NULL THEN 1 ELSE 2 END, 'text',
           CASE WHEN run = 0 THEN MAP {'role': 'model_response', 'id': 't' || turn || '-r', 'derived': 'true'}
                ELSE MAP {'role': 'injected_run', 'id': 't' || coalesce(turn, 0) || '-run' || run, 'run': run::VARCHAR, 'derived': 'true'} END
    FROM segs
    UNION ALL
    SELECT fn, CASE WHEN turn IS NULL THEN [3, run, 0] ELSE [4, turn, 3, run, 0] END,
           'heading', 'Run ' || run, CASE WHEN turn IS NULL THEN 2 ELSE 3 END, 'text',
           MAP {'heading_level': CASE WHEN turn IS NULL THEN '2' ELSE '3' END,
                'id': 't' || coalesce(turn, 0) || '-run' || run || '-h', 'derived': 'true'}
    FROM segs WHERE run > 0
), ordered AS (
    SELECT 'block' AS kind, element_type, content, level::INT AS level, encoding, attributes,
           (row_number() OVER (PARTITION BY fn ORDER BY k) - 1)::INT AS element_order, fn
    FROM b
)
SELECT COLUMNS(lambda col: filename OR col <> 'filename')
FROM (SELECT o.kind, o.element_type, o.content, o.level, o.encoding, o.attributes, o.element_order, o.fn AS filename
      FROM ordered o) final
ORDER BY ALL
)SQL";

static std::string BlocksSql(const char *events, const char *list) {
	return std::string(BLOCKS_HEAD) + events + BLOCKS_MID + list + BLOCKS_TAIL;
}
static const std::string BLOCKS_SQL = BlocksSql("read_session_events(src, runtime := runtime, subagents := subagents)",
                                                "read_session_list(src, subagents := subagents)");
static const std::string OC_BLOCKS_SQL =
    BlocksSql("read_opencode_events(db, subagents := subagents)", "read_opencode_list(db, subagents := subagents)");

// opencode keeps its sessions in one sqlite database. read_text cannot read it and sqlite_scan takes no
// glob and binds at call time, so opencode has its own entries, read live through the sqlite extension:
// read_opencode_events, read_opencode_ledger, read_opencode_list and read_opencode_session.
//
// The fence. This is the only macro that reads the database. Each SELECT names one table by a string
// literal and names its columns: session, project, message and part, and no other table. No *, no ATTACH
// (an attach would show every table to the caller's later queries). The columns read are those in OC_READ
// in scripts/make_fixtures.py, the authority: the fixture holds a marker in every other column of the four
// tables and in each of the tables not read (account, control_account, credential, session_share and
// session_message). test/sql/opencode_fence.test checks the definition and every output column.
static const char *OC_RECORDS_SQL = R"SQL(
SELECT 'session' AS oc_table, s.id AS oc_session, s.id AS id, NULL::VARCHAR AS message_id, s.time_created AS time_created,
       json_object('parent_id', s.parent_id, 'project_id', s.project_id, 'directory', s.directory, 'title', s.title,
                   'version', s.version, 'agent', s.agent, 'time_created', s.time_created,
                   'time_updated', s.time_updated, 'time_archived', s.time_archived)::VARCHAR AS data
FROM sqlite_scan(db, 'session') s
UNION ALL
SELECT 'project', s.id, p.id, NULL, p.time_created, json_object('worktree', p.worktree, 'name', p.name)::VARCHAR
FROM sqlite_scan(db, 'session') s JOIN sqlite_scan(db, 'project') p ON p.id = s.project_id
UNION ALL
SELECT 'message', m.session_id, m.id, NULL, m.time_created, m.data FROM sqlite_scan(db, 'message') m
UNION ALL
SELECT 'part', t.session_id, t.id, t.message_id, t.time_created, t.data FROM sqlite_scan(db, 'part') t
)SQL";

// The opencode records of each session in order: the session, its project, then each message by
// (time_created, id) followed by its parts by id. source_seq is that order. filename is <db>#<session id>:
// the tail and read_session number and group events per filename, so it must name one session.
static const char *OC_LINES_SQL = R"SQL(
WITH r AS MATERIALIZED (
    SELECT o.oc_table, o.oc_session AS sid, o.id, o.message_id, o.time_created, o.data,
           CASE WHEN json_valid(o.data) AND json_type(o.data) = 'OBJECT' THEN o.data::JSON END AS j
    FROM quackie_stack_opencode_records(db) o
), keyed AS (
    SELECT r.*, coalesce(m.time_created, r.time_created) AS mt, coalesce(r.message_id, r.id) AS mk
    FROM r LEFT JOIN r m ON r.oc_table = 'part' AND m.oc_table = 'message' AND m.id = r.message_id
    -- subagents := false drops a child session (one with a parent_id)
    WHERE subagents OR r.sid NOT IN (SELECT x.sid FROM r x WHERE x.oc_table = 'session' AND x.j ->> '$.parent_id' IS NOT NULL)
)
SELECT db || '#' || sid AS filename, sid AS session_id,
       row_number() OVER (PARTITION BY sid ORDER BY CASE oc_table WHEN 'session' THEN 0 WHEN 'project' THEN 1 ELSE 2 END,
                                                    mt, mk, oc_table = 'part', id) AS source_seq,
       oc_table, id, message_id, time_created, data, j
FROM keyed
)SQL";

static const char *OC_LEDGER_SQL = R"SQL(
WITH t AS (
    SELECT l.*, CASE l.oc_table WHEN 'message' THEN l.j ->> '$.role' WHEN 'part' THEN l.j ->> '$.type' END AS st
    FROM quackie_stack_opencode_lines(db, subagents := subagents) l
)
SELECT t.session_id, 'opencode' AS runtime, t.source_seq, NULL::BIGINT AS source_offset, t.id AS source_id,
       t.oc_table AS record_type, t.st AS record_subtype,
       CASE WHEN t.j IS NULL THEN 'invalid'
            WHEN t.oc_table = 'part' THEN
              CASE WHEN t.st IN ('text', 'reasoning', 'tool', 'file', 'subtask', 'compaction', 'retry') THEN 'emitted'
                   WHEN t.st IN ('agent', 'step-start', 'step-finish', 'snapshot', 'patch') THEN 'ignored'
                   ELSE 'unknown' END
            WHEN t.oc_table = 'message' THEN
              -- a message gives an event of its own only for an error or a system text
              CASE WHEN t.st = 'assistant' AND (t.j -> '$.error') IS NOT NULL THEN 'emitted'
                   WHEN t.st = 'user' AND json_type(t.j, '$.system') = 'VARCHAR' THEN 'emitted'
                   WHEN t.st IN ('user', 'assistant') THEN 'ignored'
                   ELSE 'unknown' END
            ELSE 'ignored' END AS disposition,
       json_object('oc_table', t.oc_table, 'id', t.id, 'session_id', t.session_id, 'message_id', t.message_id,
                   'time_created', t.time_created, 'data', coalesce(t.j, to_json(t.data)))::VARCHAR AS record,
       t.filename, NULL::BOOLEAN AS has_newline
FROM t
ORDER BY t.filename, t.source_seq
)SQL";

// The opencode front: opencode parts to event rows, in the same columns as the other fronts. j is
// Claude-Code-shaped, as for pi, so that the shared tail reads it unchanged.
static const char *EV_OPENCODE_SQL = R"SQL(
WITH ln AS MATERIALIZED (
    SELECT l.filename AS fn, l.session_id AS sid, l.source_seq, l.oc_table, l.id, l.message_id, l.j
    FROM quackie_stack_opencode_lines(db, subagents := subagents) l
    WHERE l.j IS NOT NULL AND l.oc_table IN ('message', 'part')
), last AS (
    -- the last record of each message: its error event goes after its parts
    SELECT fn, coalesce(message_id, id) AS m, max(source_seq) AS last_seq FROM ln GROUP BY ALL
), msg AS (
    SELECT x.fn, x.sid, x.source_seq, x.id, x.j, x.j ->> '$.role' AS role, z.last_seq,
           json_object('uuid', x.id, 'parentUuid', x.j ->> '$.parentID',
                       'timestamp', strftime(epoch_ms(try_cast(x.j ->> '$.time.created' AS BIGINT)), '%Y-%m-%dT%H:%M:%S.%gZ'),
                       'message', json_object(
                         'model', CASE WHEN x.j ->> '$.role' = 'assistant' THEN (x.j ->> '$.providerID') || '/' || (x.j ->> '$.modelID') END,
                         'usage', json_object('input_tokens', x.j -> '$.tokens.input', 'output_tokens', x.j -> '$.tokens.output',
                                              'cache_read_input_tokens', x.j -> '$.tokens.cache.read',
                                              'cache_creation_input_tokens', x.j -> '$.tokens.cache.write'))) AS mj,
           json_object('cost', x.j -> '$.cost', 'tokens_reasoning', x.j -> '$.tokens.reasoning', 'finish', x.j -> '$.finish',
                       'summary', x.j -> '$.summary', 'mode', x.j -> '$.mode', 'agent', x.j -> '$.agent') AS rj
    FROM ln x JOIN last z ON z.fn = x.fn AND z.m = x.id
    WHERE x.oc_table = 'message'
), pt AS (
    SELECT p.fn, p.sid, p.source_seq, p.id, p.j AS pj, p.j ->> '$.type' AS ptype, m.id AS msg_id, m.role, m.rj,
           json_merge_patch(m.mj, json_object('uuid', p.id, 'parentUuid', m.id,
             'timestamp', strftime(epoch_ms(coalesce(try_cast(p.j ->> '$.time.start' AS BIGINT), try_cast(p.j ->> '$.state.time.start' AS BIGINT),
                                                     try_cast(m.j ->> '$.time.created' AS BIGINT))), '%Y-%m-%dT%H:%M:%S.%gZ'))) AS j,
           coalesce(p.j ->> '$.synthetic' = 'true', false) AS syn
    FROM ln p JOIN msg m ON m.fn = p.fn AND m.id = p.message_id
    WHERE p.oc_table = 'part'
), agg AS (
    -- per message: the text of its typed parts (for the peer rule), its first typed text part, its first event
    SELECT fn, msg_id,
           string_agg(pj ->> '$.text', '' ORDER BY source_seq) FILTER (ptype = 'text' AND NOT syn) AS text_all,
           min(source_seq) FILTER (ptype = 'text') AS first_text,
           min(source_seq) FILTER (ptype IN ('text', 'reasoning', 'tool', 'file', 'subtask', 'compaction', 'retry')) AS first_ev
    FROM pt GROUP BY ALL
), pa AS (
    SELECT pt.*,
           -- a user message of only <cof-say> blocks is a peer, the pi rule
           CASE WHEN pt.role = 'assistant' THEN 'agent'
                WHEN pt.syn THEN 'harness'
                WHEN coalesce(a.text_all, '') <> ''
                     AND trim(regexp_replace(a.text_all, '<cof-say\b[^>]*>.*?</cof-say>', '', 'gs'), E' \t\r\n') = '' THEN 'peer'
                ELSE 'user' END AS who,
           pt.source_seq = a.first_text AS is_first_text,
           CASE WHEN pt.role = 'assistant' AND pt.source_seq = a.first_ev THEN pt.rj END AS rec,
           CASE WHEN pt.role = 'assistant' THEN pt.msg_id END AS amid
    FROM pt JOIN agg a ON a.fn = pt.fn AND a.msg_id = pt.msg_id
), ev AS (
    -- text: a typed user text opens a turn, a peer or a synthetic text opens a run
    SELECT fn, sid, source_seq, NULL::BIGINT AS source_offset, 0::BIGINT AS source_part, j,
           CASE WHEN role = 'user' AND is_first_text THEN CASE WHEN who = 'user' THEN 'turn' ELSE 'run' END END AS trig,
           who AS actor, 'message' AS kind, NULL::VARCHAR AS tool, NULL::VARCHAR AS call_id, 'markdown' AS format,
           pj ->> '$.text' AS content,
           CASE WHEN rec IS NOT NULL OR syn OR pj ->> '$.ignored' = 'true'
                THEN json_object('ignored', pj -> '$.ignored', 'synthetic', pj -> '$.synthetic', 'record', rec)::VARCHAR END AS data,
           NULL::VARCHAR AS cof_doc_id, amid AS mid
    FROM pa WHERE ptype = 'text'
    UNION ALL
    SELECT fn, sid, source_seq, NULL, 0, j, NULL, 'agent', 'thinking', NULL, NULL, 'text', pj ->> '$.text',
           CASE WHEN rec IS NOT NULL THEN json_object('record', rec)::VARCHAR END, NULL, amid
    FROM pa WHERE ptype = 'reasoning'
    UNION ALL
    -- a tool part holds the call and its result: two events, linked by opencode's callID
    SELECT fn, sid, source_seq, NULL, 0, j, NULL, 'agent', 'tool_call', pj ->> '$.tool', pj ->> '$.callID', 'json', NULL,
           json_object('input', pj -> '$.state.input', 'status', pj ->> '$.state.status', 'record', rec)::VARCHAR, NULL, amid
    FROM pa WHERE ptype = 'tool'
    UNION ALL
    SELECT fn, sid, source_seq, NULL, 1, j, NULL, 'tool', 'tool_result', pj ->> '$.tool', pj ->> '$.callID', 'text',
           CASE WHEN pj ->> '$.state.status' = 'error' THEN pj ->> '$.state.error' ELSE pj ->> '$.state.output' END,
           json_object('is_error', pj ->> '$.state.status' = 'error', 'title', pj -> '$.state.title',
                       'metadata', pj -> '$.state.metadata')::VARCHAR, NULL, amid
    FROM pa WHERE ptype = 'tool' AND pj ->> '$.state.status' IN ('completed', 'error')
    UNION ALL
    -- a file: its name, else its url when that is not a data: url
    SELECT fn, sid, source_seq, NULL, 0, j, NULL, who, 'message', NULL, NULL, 'text',
           coalesce(pj ->> '$.filename', CASE WHEN NOT starts_with(coalesce(pj ->> '$.url', ''), 'data:') THEN pj ->> '$.url' END),
           json_object('mime', pj -> '$.mime', 'url_kind', regexp_extract(pj ->> '$.url', '^([A-Za-z][A-Za-z0-9+.-]*):', 1),
                       'record', rec)::VARCHAR, NULL, amid
    FROM pa WHERE ptype = 'file'
    UNION ALL
    -- a subtask: the user starts a sub-agent. opencode writes no call id: the part id stands in
    SELECT fn, sid, source_seq, NULL, 0, j, 'run', 'user', 'tool_call', 'subtask', id, 'json', NULL,
           json_object('input', json_object('prompt', pj -> '$.prompt', 'description', pj -> '$.description',
                                            'agent', pj -> '$.agent', 'command', pj -> '$.command'))::VARCHAR, NULL, amid
    FROM pa WHERE ptype = 'subtask'
    UNION ALL
    SELECT fn, sid, source_seq, NULL, 0, j, NULL, 'harness', 'compaction', NULL, NULL, 'markdown', NULL,
           json_object('auto', pj -> '$.auto', 'overflow', pj -> '$.overflow', 'tail_start_id', pj -> '$.tail_start_id')::VARCHAR,
           NULL, amid
    FROM pa WHERE ptype = 'compaction'
    UNION ALL
    SELECT fn, sid, source_seq, NULL, 0, j, NULL, 'harness', 'error', NULL, NULL, 'text',
           coalesce(pj ->> '$.error.data.message', pj ->> '$.error.name'),
           json_object('error_name', pj -> '$.error.name', 'attempt', pj -> '$.attempt')::VARCHAR, NULL, amid
    FROM pa WHERE ptype = 'retry'
    UNION ALL
    -- an assistant message that ended on an error (MessageAbortedError: the user stopped it), after its parts
    SELECT fn, sid, last_seq, NULL, 999, mj, NULL, 'harness', 'error', NULL, NULL, 'text',
           coalesce(j ->> '$.error.data.message', j ->> '$.error.name'),
           json_object('error_name', j -> '$.error.name', 'error', j -> '$.error')::VARCHAR, NULL, id
    FROM msg WHERE role = 'assistant' AND (j -> '$.error') IS NOT NULL
    UNION ALL
    -- opencode does not store its system prompt: a user message's system text is the caller's extra part of it
    SELECT fn, sid, source_seq, NULL, 0, mj, NULL, 'harness', 'system_prompt', NULL, NULL, 'markdown', j ->> '$.system',
           json_object('partial', true)::VARCHAR, NULL, NULL
    FROM msg WHERE role = 'user' AND json_type(j, '$.system') = 'VARCHAR'
)
SELECT ev.*, 'opencode' AS runtime FROM ev
)SQL";

static const char *OC_EVENTS_HEAD = R"SQL(
WITH ev AS (
    SELECT o.* FROM quackie_stack_ev_opencode(db, subagents := subagents) o
)SQL";
static const std::string OC_EVENTS_SQL = std::string(OC_EVENTS_HEAD) + EVENTS_TAIL;

static const char *OC_SESSIONS_SQL = R"SQL(
WITH l AS MATERIALIZED (
    SELECT * FROM read_opencode_ledger(db, subagents := subagents)
), s AS (
    SELECT l.filename AS fn, l.session_id AS sid, l.record::JSON -> '$.data' AS d FROM l WHERE l.record_type = 'session'
), c AS (
    SELECT l.filename AS fn, count(*) FILTER (l.disposition = 'unknown') AS u, count(*) FILTER (l.disposition = 'invalid') AS i
    FROM l GROUP BY l.filename
)
SELECT s.sid AS session_id, 'opencode' AS runtime, s.d ->> '$.title' AS title, s.d ->> '$.parent_id' AS parent_session_id,
       NULL::VARCHAR AS parent_call_id, CASE WHEN s.d ->> '$.parent_id' IS NOT NULL THEN s.d ->> '$.agent' END AS agent_type,
       strftime(epoch_ms(try_cast(s.d ->> '$.time_created' AS BIGINT)), '%Y-%m-%dT%H:%M:%S.%gZ') AS started_at,
       strftime(epoch_ms(try_cast(s.d ->> '$.time_updated' AS BIGINT)), '%Y-%m-%dT%H:%M:%S.%gZ') AS ended_at,
       s.d ->> '$.directory' AS cwd, NULL::VARCHAR AS git_branch, c.u AS unknown_records, c.i AS invalid_records,
       s.fn AS filename
FROM s JOIN c ON c.fn = s.fn
ORDER BY s.fn
)SQL";
// clang-format on

static const DefaultMacro CHATLOG_SCALAR_MACROS[] = {
    {DEFAULT_SCHEMA, "quackie_stack_cc_disposition", CC_DISPOSITION_SQL},
    {DEFAULT_SCHEMA, "quackie_stack_agy_pair", AGY_PAIR_SQL},
    {DEFAULT_SCHEMA, "quackie_stack_redact", REDACT_SQL},
    {DEFAULT_SCHEMA, "quackie_stack_card_src", CARD_SRC_SQL},
};

static const DefaultTableMacro CHATLOG_MACROS[] = {
    {DEFAULT_SCHEMA,
     "quackie_stack_lines",
     {"src", nullptr},
     {{"subagents", "true"},
      {"keep_blank", "false"},
      {"all_files", "false"},
      {"only_rt", "NULL::VARCHAR"},
      {nullptr, nullptr}},
     INTERNAL_LINES_SQL},
    {DEFAULT_SCHEMA,
     "read_session_lines",
     {"src", nullptr},
     {{"subagents", "true"}, {"keep_blank", "false"}, {"all_files", "false"}, {nullptr, nullptr}},
     LINES_SQL},
    {DEFAULT_SCHEMA,
     "read_session_ledger",
     {"src", nullptr},
     {{"subagents", "true"}, {"keep_blank", "false"}, {"all_files", "false"}, {nullptr, nullptr}},
     RECORDS_SQL},
    {DEFAULT_SCHEMA,
     "read_session_records",
     {"src", nullptr},
     {{"subagents", "true"}, {nullptr, nullptr}},
     RAW_RECORDS_SQL},
    {DEFAULT_SCHEMA,
     "quackie_stack_ev_claude_code",
     {"src", nullptr},
     {{"subagents", "true"}, {nullptr, nullptr}},
     EV_CLAUDE_CODE_SQL},
    {DEFAULT_SCHEMA,
     "quackie_stack_ev_codex",
     {"src", nullptr},
     {{"subagents", "true"}, {nullptr, nullptr}},
     EV_CODEX_SQL},
    {DEFAULT_SCHEMA, "quackie_stack_ev_pi", {"src", nullptr}, {{"subagents", "true"}, {nullptr, nullptr}}, EV_PI_SQL},
    {DEFAULT_SCHEMA, "quackie_stack_ev_agy", {"src", nullptr}, {{"subagents", "true"}, {nullptr, nullptr}}, EV_AGY_SQL},
    {DEFAULT_SCHEMA,
     "read_session_events",
     {"src", nullptr},
     {{"runtime", "'auto'"}, {"subagents", "true"}, {nullptr, nullptr}},
     EVENTS_SQL.c_str()},
    {DEFAULT_SCHEMA,
     "quackie_stack_card_events",
     {"src", nullptr},
     {{"runtime", "'auto'"}, {"subagents", "true"}, {nullptr, nullptr}},
     CARD_EVENTS_SQL.c_str()},
    {DEFAULT_SCHEMA,
     "read_session_pending",
     {"src", nullptr},
     {{"runtime", "'auto'"}, {"subagents", "false"}, {nullptr, nullptr}},
     PENDING_SQL},
    {DEFAULT_SCHEMA, "read_session_list", {"src", nullptr}, {{"subagents", "true"}, {nullptr, nullptr}}, SESSIONS_SQL},
    {DEFAULT_SCHEMA, "read_session_card", {"src", nullptr}, {{"runtime", "'auto'"}, {nullptr, nullptr}}, CARD_SQL},
    {DEFAULT_SCHEMA,
     "read_session",
     {"src", nullptr},
     {{"runtime", "'auto'"},
      {"subagents", "true"},
      {"parse_messages", "['user', 'agent']"},
      {"filename", "true"},
      {nullptr, nullptr}},
     BLOCKS_SQL.c_str()},
    {DEFAULT_SCHEMA, "quackie_stack_opencode_records", {"db", nullptr}, {{nullptr, nullptr}}, OC_RECORDS_SQL},
    {DEFAULT_SCHEMA,
     "quackie_stack_opencode_lines",
     {"db", nullptr},
     {{"subagents", "true"}, {nullptr, nullptr}},
     OC_LINES_SQL},
    {DEFAULT_SCHEMA,
     "read_opencode_ledger",
     {"db", nullptr},
     {{"subagents", "true"}, {nullptr, nullptr}},
     OC_LEDGER_SQL},
    {DEFAULT_SCHEMA,
     "quackie_stack_ev_opencode",
     {"db", nullptr},
     {{"subagents", "true"}, {nullptr, nullptr}},
     EV_OPENCODE_SQL},
    {DEFAULT_SCHEMA,
     "read_opencode_events",
     {"db", nullptr},
     {{"subagents", "true"}, {nullptr, nullptr}},
     OC_EVENTS_SQL.c_str()},
    {DEFAULT_SCHEMA,
     "read_opencode_list",
     {"db", nullptr},
     {{"subagents", "true"}, {nullptr, nullptr}},
     OC_SESSIONS_SQL},
    {DEFAULT_SCHEMA,
     "read_opencode_session",
     {"db", nullptr},
     {{"subagents", "true"}, {"parse_messages", "['user', 'agent']"}, {"filename", "true"}, {nullptr, nullptr}},
     OC_BLOCKS_SQL.c_str()},
};

void RegisterChatlogMacros(ExtensionLoader &loader) {
	for (auto &macro : CHATLOG_SCALAR_MACROS) {
		auto info = DefaultFunctionGenerator::CreateInternalMacroInfo(macro);
		loader.RegisterFunction(*info);
	}
	for (auto &macro : CHATLOG_MACROS) {
		auto info = DefaultTableFunctionGenerator::CreateTableMacroInfo(macro);
		loader.RegisterFunction(*info);
	}
}

} // namespace duckdb
