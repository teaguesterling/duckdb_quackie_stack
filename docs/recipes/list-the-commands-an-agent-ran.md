# Pull every command that an agent ran

Use this when you want to review the shell commands of past agent sessions, and which ones failed.

## Install

```sql
INSTALL quackie_stack FROM community;
LOAD quackie_stack;
```

## Make the input

Real logs are in `~/.claude/projects/` (Claude Code). This invented log has the same shape.

```bash
mkdir logs
cat > logs/aaaa1111.jsonl <<'EOF'
{"type":"user","uuid":"a1","timestamp":"2026-03-02T10:00:00.000Z","sessionId":"aaaa1111","message":{"role":"user","content":"Fix the login bug"}}
{"type":"assistant","uuid":"a2","parentUuid":"a1","timestamp":"2026-03-02T10:01:00.000Z","sessionId":"aaaa1111","message":{"id":"m1","role":"assistant","model":"model-x","content":[{"type":"tool_use","id":"t1","name":"Bash","input":{"command":"pytest -q tests/test_login.py"}}]}}
{"type":"user","uuid":"a3","parentUuid":"a2","timestamp":"2026-03-02T10:02:00.000Z","sessionId":"aaaa1111","message":{"role":"user","content":[{"type":"tool_result","tool_use_id":"t1","content":"1 failed","is_error":true}]}}
{"type":"assistant","uuid":"a4","parentUuid":"a3","timestamp":"2026-03-02T10:03:00.000Z","sessionId":"aaaa1111","message":{"id":"m2","role":"assistant","model":"model-x","content":[{"type":"tool_use","id":"t2","name":"Bash","input":{"command":"git commit -am 'fix login'"}}]}}
{"type":"user","uuid":"a5","parentUuid":"a4","timestamp":"2026-03-02T10:04:00.000Z","sessionId":"aaaa1111","message":{"role":"user","content":[{"type":"tool_result","tool_use_id":"t2","content":"1 file changed","is_error":false}]}}
EOF
```

## Query

```sql
CREATE TABLE ev AS FROM read_session_events('logs/**/*.jsonl');

SELECT c.session_id, c.ts,
       c.data ->> '$.input.command' AS command,
       r.data ->> '$.is_error' = 'true' AS failed
FROM ev c
LEFT JOIN ev r ON r.session_id = c.session_id AND r.call_id = c.call_id AND r.kind = 'tool_result'
WHERE c.kind = 'tool_call' AND c.tool = 'Bash'
ORDER BY c.ts;
```

## Output

```text
┌────────────┬──────────────────────────┬───────────────────────────────┬────────┐
│ session_id │            ts            │            command            │ failed │
├────────────┼──────────────────────────┼───────────────────────────────┼────────┤
│ aaaa1111   │ 2026-03-02T10:01:00.000Z │ pytest -q tests/test_login.py │ true   │
│ aaaa1111   │ 2026-03-02T10:03:00.000Z │ git commit -am 'fix login'    │ false  │
└────────────┴──────────────────────────┴───────────────────────────────┴────────┘
```

## Notes and limits

- `tool = 'Bash'` is the shell tool of Claude Code. Other agents use other tool names. Run `SELECT DISTINCT tool FROM ev` to see them.
- `call_id` joins a call to its result. A call with no result gives `NULL` in `failed`.
- The logs of pi and agy also work (from the reference docs, not tested here).
- Commands can hold secrets. Read the result before you share it.

Combines with: [Find your expensive or failed agent sessions](find-expensive-or-failed-sessions.md).

Tested on DuckDB 2.0.1, quackie_stack 0.1.0.
