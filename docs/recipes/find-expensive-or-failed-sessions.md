# Find your expensive or failed agent sessions

Use this when you want to know which coding-agent sessions used many tokens or had failing tool calls.

## Install

```sql
INSTALL quackie_stack FROM community;
LOAD quackie_stack;
```

## Make the input

Real logs are in `~/.claude/projects/` (Claude Code). These two invented logs have the same shape.

```bash
mkdir logs
cat > logs/aaaa1111.jsonl <<'EOF'
{"type":"custom-title","customTitle":"Fix login bug","sessionId":"aaaa1111"}
{"type":"user","uuid":"a1","timestamp":"2026-03-02T10:00:00.000Z","sessionId":"aaaa1111","message":{"role":"user","content":"Fix the login bug"}}
{"type":"assistant","uuid":"a2","parentUuid":"a1","timestamp":"2026-03-02T10:01:00.000Z","sessionId":"aaaa1111","message":{"id":"m1","role":"assistant","model":"model-x","content":[{"type":"tool_use","id":"t1","name":"Bash","input":{"command":"pytest -q tests/test_login.py"}}],"usage":{"input_tokens":1200,"output_tokens":300,"cache_read_input_tokens":40000,"cache_creation_input_tokens":5000}}}
{"type":"user","uuid":"a3","parentUuid":"a2","timestamp":"2026-03-02T10:02:00.000Z","sessionId":"aaaa1111","message":{"role":"user","content":[{"type":"tool_result","tool_use_id":"t1","content":"1 failed","is_error":true}]}}
{"type":"assistant","uuid":"a4","parentUuid":"a3","timestamp":"2026-03-02T10:03:00.000Z","sessionId":"aaaa1111","message":{"id":"m2","role":"assistant","model":"model-x","content":[{"type":"tool_use","id":"t2","name":"Bash","input":{"command":"pytest -q tests/test_login.py -x"}}],"usage":{"input_tokens":900,"output_tokens":200,"cache_read_input_tokens":45000,"cache_creation_input_tokens":1000}}}
{"type":"user","uuid":"a5","parentUuid":"a4","timestamp":"2026-03-02T10:04:00.000Z","sessionId":"aaaa1111","message":{"role":"user","content":[{"type":"tool_result","tool_use_id":"t2","content":"3 passed","is_error":false}]}}
EOF
cat > logs/bbbb2222.jsonl <<'EOF'
{"type":"custom-title","customTitle":"Update the README","sessionId":"bbbb2222"}
{"type":"user","uuid":"b1","timestamp":"2026-03-03T09:00:00.000Z","sessionId":"bbbb2222","message":{"role":"user","content":"Update the README"}}
{"type":"assistant","uuid":"b2","parentUuid":"b1","timestamp":"2026-03-03T09:01:00.000Z","sessionId":"bbbb2222","message":{"id":"m3","role":"assistant","model":"model-x","content":[{"type":"tool_use","id":"t3","name":"Bash","input":{"command":"git diff --stat"}}],"usage":{"input_tokens":500,"output_tokens":100,"cache_read_input_tokens":8000,"cache_creation_input_tokens":400}}}
{"type":"user","uuid":"b3","parentUuid":"b2","timestamp":"2026-03-03T09:02:00.000Z","sessionId":"bbbb2222","message":{"role":"user","content":[{"type":"tool_result","tool_use_id":"t3","content":"README.md | 4 +-","is_error":false}]}}
EOF
```

## Query

```sql
SELECT l.title,
       sum(e.tokens_output) AS output_tokens,
       sum(e.tokens_cache_read) AS cache_read,
       sum(e.tokens_cache_write) AS cache_write,
       count(*) FILTER (WHERE e.kind = 'tool_call') AS tool_calls,
       count(*) FILTER (WHERE e.kind = 'tool_result' AND e.data ->> '$.is_error' = 'true'
                           OR e.kind = 'error') AS failures
FROM read_session_events('logs/**/*.jsonl') e
JOIN read_session_list('logs/**/*.jsonl') l USING (session_id)
GROUP BY l.session_id, l.title
ORDER BY cache_read DESC;
```

## Output

```text
┌───────────────────┬───────────────┬────────────┬─────────────┬────────────┬──────────┐
│       title       │ output_tokens │ cache_read │ cache_write │ tool_calls │ failures │
├───────────────────┼───────────────┼────────────┼─────────────┼────────────┼──────────┤
│ Fix login bug     │ 500           │ 85000      │ 6000        │ 2          │ 1        │
│ Update the README │ 100           │ 8000       │ 400         │ 1          │ 0        │
└───────────────────┴───────────────┴────────────┴─────────────┴────────────┴──────────┘
```

## Notes and limits

- The counts are tokens, not money. Price them yourself by model.
- `failures` counts tool results marked as errors and `error` events. A command that exits 0 with a bad result does not count.
- A sub-agent is its own session. `read_session_list` gives `parent_session_id` to join them.
- A file that is not valid UTF-8 makes the whole query fail (from the reference docs, not tested here).
- Real logs can hold secrets and private text. Do not share query results without reading them.

Combines with: [Pull every command an agent ran](list-the-commands-an-agent-ran.md).

Tested on DuckDB 2.0.1, quackie_stack 0.1.0.
