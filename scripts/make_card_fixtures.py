# writes the synthetic logs of test/sql/card.test; no real transcript text
import datetime, json, os
root = 'test/data/card'
T0 = datetime.datetime(2026, 1, 1)
def ts(s):
    return (T0 + datetime.timedelta(seconds=s)).strftime('%Y-%m-%dT%H:%M:%SZ')
def w(path, recs):
    p = os.path.join(root, path)
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, 'w') as f:
        f.write(''.join(json.dumps(r) + '\n' for r in recs))

# ---- Claude Code
N = [0]
def cc(role, content, t, stop=None, usage=None, side=False, compact=False):
    N[0] += 1
    m = {'role': role, 'content': content}
    if role == 'assistant':
        m.update(id='m%d' % N[0], model='m1', stop_reason=stop or 'tool_use')
        if usage:
            m['usage'] = dict(zip(('input_tokens', 'output_tokens', 'cache_read_input_tokens', 'cache_creation_input_tokens'), usage))
    r = {'type': role, 'uuid': 'u%d' % N[0], 'timestamp': ts(t), 'isSidechain': side, 'message': m}
    if role == 'user' and isinstance(content, str) and not side:
        r['origin'] = {'kind': 'human'}
    if compact:
        r['isCompactSummary'] = True
    return r
def use(i, name, **inp):
    return [{'type': 'tool_use', 'id': i, 'name': name, 'input': inp}]
def res(i, text='ok', err=False):
    p = {'type': 'tool_result', 'tool_use_id': i, 'content': text}
    if err:
        p['is_error'] = True
    return [p]
def txt(t):
    return [{'type': 'text', 'text': t}]
def title(t):
    return {'type': 'ai-title', 'aiTitle': t}
def cw(name, recs):
    w('claude/%s.jsonl' % name, recs)

R = lambda: [cc('user', 'build the thing please', 0),
    cc('assistant', use('c1', 'Read', file_path='/w/a.py'), 10, usage=(100, 10, 5, 7)), cc('user', res('c1'), 11),
    cc('assistant', use('c2', 'Edit', file_path='/w/a.py'), 20, usage=(200, 20, 0, 0)), cc('user', res('c2'), 21),
    cc('assistant', use('c3', 'Write', file_path='/w/b.py'), 30), cc('user', res('c3'), 31),
    cc('assistant', use('c4', 'Bash', command='API_TOKEN=s3cr3t-marker pytest -q'), 40), cc('user', res('c4', '1 passed'), 41),
    cc('assistant', use('c5', 'Bash', command='git commit -m "msg-marker"'), 50),
    cc('user', res('c5', '[feat/x 0123456abcdef] msg-marker\n 1 file changed'), 51),
    cc('assistant', use('c6', 'Bash', command='gh pr create --title t'), 60),
    cc('user', res('c6', 'https://github.com/octo/repo/pull/7'), 61),
    cc('assistant', use('c7', 'Bash', command='ls /nope'), 70), cc('user', res('c7', 'ls: cannot access', True), 71),
    cc('assistant', txt('all done'), 1000, 'end_turn'), title('Rich fixture')]
rich = R()
for r in rich[:-1]:
    r['cwd'] = '/w'
rich[0]['gitBranch'] = 'main'
rich[-2]['gitBranch'] = 'feat/x'
N[0] = 0; cw('rich', rich)

N[0] = 0
cw('with_sub', [cc('user', 'go', 0), cc('assistant', use('c1', 'Read', file_path='/w/m.py'), 1, usage=(10, 1, 0, 0)),
                cc('user', res('c1'), 2), cc('assistant', txt('done'), 3, 'end_turn')])
N[0] = 0
w('claude/with_sub/subagents/agent-a1.jsonl',
  [cc('user', 'task', 1, side=True), cc('assistant', use('s1', 'Read', file_path='/w/s.py'), 2, usage=(50, 5, 0, 0), side=True),
   cc('user', res('s1'), 3, side=True), cc('assistant', txt('ok'), 4, 'end_turn', side=True)])

N[0] = 0
cw('manyfiles', [cc('user', 'go', 0),
    cc('assistant', [use('r%d' % i, 'Read', file_path='/w/f%03d.txt' % i)[0] for i in range(205)], 1),
    cc('user', [res('r%d' % i)[0] for i in range(205)], 2), cc('assistant', txt('done'), 3, 'end_turn')])

N[0] = 0
cw('titled', [cc('user', 'go', 0), title('Machine title'), {'type': 'custom-title', 'customTitle': 'Named by user'},
              cc('assistant', txt('ok'), 1, 'end_turn')])
# the first word of a command, with a secret in a leading NAME=value word that the shell would read as one word
HEADS = ['TOKEN="a secret b" deploy1', "TOKEN='a secret b' deploy2", 'TOKEN=a\\ secret deploy3', 'TOKEN=abc/secret',
         'TOKEN="unbalanced secret rest', '/usr/bin/git status', 'A=1 B=2 make', '$(which secret) x',
         'TOKEN=$(echo secret | x) cmd1', 'TOKEN=`echo secret` cmd2', 'A=(a secret b) cmd3', "TOKEN=$'a\\' secret b' cmd4"]
N[0] = 0
hr = [cc('user', 'go', 0)]
for k, cmd in enumerate(HEADS):
    hr += [cc('assistant', use('h%d' % k, 'Bash', command=cmd), 1 + 2 * k), cc('user', res('h%d' % k), 2 + 2 * k)]
cw('heads', hr + [cc('assistant', txt('ok'), 99, 'end_turn')])
N[0] = 0
cw('longreq', [cc('user', 'x' * 300, 0), cc('assistant', txt('ok'), 1, 'end_turn')])

ENDS = {
    'e_error': lambda: [cc('user', 'go', 0), cc('assistant', use('c1', 'Bash', command='false'), 1),
                        cc('user', res('c1', 'failed', True), 2)],
    'e_interrupted': lambda: [cc('user', 'go', 0), cc('assistant', use('c1', 'Bash', command='sleep 9'), 1)],
    'e_waiting': lambda: [cc('user', 'go', 0), cc('assistant', txt('ready'), 1, 'end_turn')],
    'e_unanswered': lambda: [cc('user', 'go', 0), cc('assistant', txt('ready'), 1, 'end_turn'), cc('user', 'and then', 2)],
    'e_compacted': lambda: [cc('user', 'go', 0), cc('assistant', txt('ready'), 1, 'end_turn'),
                            cc('user', 'summary of the session', 2, compact=True)],
    'e_empty': lambda: [title('Only a title')],
    # an error that the agent answered, and a call that a later message closed, do not end the log
    'e_error_answered': lambda: [cc('user', 'go', 0), cc('assistant', use('c1', 'Bash', command='false'), 1),
                                 cc('user', res('c1', 'failed', True), 2), cc('assistant', txt('will retry'), 3, 'end_turn')],
    'e_crashed_closed': lambda: [cc('user', 'go', 0), cc('assistant', use('c1', 'Bash', command='crash'), 1),
                                 cc('assistant', txt('went on'), 2, 'end_turn')],
    # the log stops after a result that no message answers: the agent was cut mid-turn, with no open call
    'e_result_last': lambda: [cc('user', 'go', 0), cc('assistant', use('c1', 'Bash', command='ls'), 1), cc('user', res('c1'), 2)],
}
for name, make in ENDS.items():
    N[0] = 0; cw(name, make())

# ---- pi
def pi(sid, *msgs, extra=()):
    out = [{'type': 'session', 'version': 3, 'id': 'pi_' + sid, 'cwd': '/w'}]
    for k, m in enumerate(msgs, 1):
        out.append({'type': 'message', 'id': 'e%d' % k, 'parentId': None, 'timestamp': ts(k * 10), 'message': m})
    return out + list(extra)
pu = {'role': 'user', 'content': 'build the thing please'}
def pcall(i, name, **args):
    return {'role': 'assistant', 'stopReason': 'toolUse', 'model': 'pm',
            'content': [{'type': 'toolCall', 'id': i, 'name': name, 'arguments': args}]}
def pres(i, name, text='ok', err=False):
    return {'role': 'toolResult', 'toolCallId': i, 'toolName': name, 'isError': err, 'content': txt(text)}
pstop = {'role': 'assistant', 'stopReason': 'stop', 'model': 'pm', 'content': txt('all done')}
def pw(name, recs):
    w('pi/%s.jsonl' % name, recs)
pw('rich', pi('rich', pu, pcall('p1', 'read', path='/w/a.py'), pres('p1', 'read'),
              pcall('p2', 'write', path='/w/b.py'), pres('p2', 'write'),
              pcall('p3', 'bash', command='git commit -m "msg-marker"'),
              pres('p3', 'bash', '[main 89abcdef0] msg-marker'),
              pcall('p4', 'bash', command='ls /nope'), pres('p4', 'bash', 'no such', True), pstop))
pw('e_error', pi('e_error', pu, pcall('p1', 'bash', command='false'), pres('p1', 'bash', 'failed', True)))
pw('e_interrupted', pi('e_interrupted', pu, pcall('p1', 'bash', command='sleep 9')))
pw('e_waiting', pi('e_waiting', pu, pstop))
pw('e_unanswered', pi('e_unanswered', pu, pstop, pu))
pw('e_compacted', pi('e_compacted', pu, pstop,
                     extra=[{'type': 'compaction', 'id': 'e9', 'parentId': None, 'timestamp': ts(90),
                             'summary': 'summary of the session', 'firstKeptEntryId': 'e1', 'tokensBefore': 10}]))
pw('e_empty', pi('e_empty'))
# no end rule fits: the last event is a harness error
pw('e_other', pi('e_other', pu, {'role': 'assistant', 'stopReason': 'error', 'errorMessage': 'boom', 'content': []}))
pw('titled', pi('titled', pu, pstop, extra=[{'type': 'session_info', 'id': 'e9', 'parentId': None, 'timestamp': ts(90), 'name': 'Named in pi'}]))

# ---- agy
def agy(sid, *steps):
    out = [dict({'step_index': k, 'source': 'MODEL', 'type': 'PLANNER_RESPONSE', 'created_at': ts(k * 10)}, **s)
           for k, s in enumerate(steps)]
    w('agy/brain/agy_%s/.system_generated/logs/transcript.jsonl' % sid, out)
au = {'source': 'USER_EXPLICIT', 'type': 'USER_INPUT', 'content': 'build the thing please'}
def acall(cmd):
    return {'tool_calls': [{'name': 'run_command', 'args': {'command': cmd}}]}
said = {'content': 'all done'}
agy('rich', au, acall('git commit -m "msg-marker"'), {'type': 'GENERIC', 'content': '[main 4567890ab] msg-marker'}, said)
agy('e_error', au, acall('false'), {'type': 'GENERIC', 'content': 'failed', 'error': 'exit 1'})
agy('e_interrupted', au, acall('sleep 9'))
agy('e_waiting', au, said)
agy('e_unanswered', au, said, au)
agy('e_compacted', au, said, {'type': 'CHECKPOINT', 'content': 'summary of the session'})

# ---- fixtures for the review fixes (made-up tokens only: every one holds FAKE)
def wraw(path, text):
    p = os.path.join(root, path)
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, 'w') as f:
        f.write(text)
# a secret in the first message or the title must not reach a column: one session per form
REDACT = [
    'export API_KEY=sk-ant-FAKE0123456789 && deploy',
    'env TOKEN=FAKEvalue1 deploy now',
    'curl --token=FAKEvalue2 https://host/x',
    'curl -H "Authorization: Bearer ghp_FAKEFAKE" https://host/x',
    'send Authorization: Basic FAKEbasic1 to the host',
    'use Bearer FAKEbearer1234 for the call',
    'clone https://bob:FAKEpw@host/repo.git first',
    'TOKEN="a FAKEquoted b" deploy',
    'TOKEN="FAKEunbalanced secret rest',
    "TOKEN='FAKEsingle b' deploy",
    'TOKEN=abc"FAKEjoined b"tail deploy',
    'my key is ghp_FAKEtoken1234567 ok',
    'aws key AKIAFAKEFAKEFAKE12 ok',
    'token sk-ant-FAKE0123456789 ok',
    'slack xoxb-FAKE-0123456789 ok',
    'jwt eyJFAKE0123456789.abc ok',
    'a long word FAKE0123456789abcdefghijklmnopqrstuvwxyz ok',
    # a value with an escape, a URL password with no user name, other forms of a header
    'TOKEN=a\\ FAKEescaped b deploy',
    'TOKEN="a \\" FAKEesc2 b" deploy',
    'deploy TOKEN=FAKEtrail\\',
    'redis://:FAKEpw@host/0 is the cache',
    'Authorization: ApiKey FAKEkey123 was sent',
    '{"Authorization": "Bearer FAKEjson1"}',
    'Authorization=FAKEeq1 was sent',
    'curl -H "X-Api-Key: FAKEhdr1" https://host',
    # a scheme with a digit or an underscore, a quoted value after the scheme, an escaped quote in a JSON header
    'Authorization: Bearer2 FAKEkey4 was sent',
    'Authorization: Foo_Bar FAKEund1 was sent',
    'Authorization: Bearer "FAKEshort1" was sent',
    "Authorization: Basic 'FAKEshort2' was sent",
    '{\\"Authorization\\": \\"Bearer FAKEesc3\\"}',
    # a header, then the next argument: the header value must not run into the next secret
    '-H "Authorization: Bearer FAKEhdr2" --password="FAKEhunter2"',
    '-H "X-Api-Key: FAKEk1" DB_PASSWORD="my FAKEsecret"',
    "-H 'Authorization: Bearer '\"FAKEs3cret\"",
    # a header written with an equals sign
    'Authorization=Bearer FAKEeq2 was sent',
    'curl --header=X-Api-Key:FAKEeq3 --header=X-Api-Key: FAKEeq4 x',
    # an unquoted header value, then an assignment with a quoted value
    '--api-key=FAKEa1 --password="FAKEhunter3"',
    'x-api-key: FAKEa2 DB_PASSWORD="two FAKEwords"',
    '--api-key="FAKEa3\'def"',
]
for k, msg in enumerate(REDACT):
    N[0] = 0
    wraw('redact/r%02d.jsonl' % k, ''.join(json.dumps(r) + '\n' for r in
         [cc('user', msg, 0), cc('assistant', txt('ok'), 1, 'end_turn')]))
N[0] = 0
w('redact/r_title.jsonl', [cc('user', 'go', 0), cc('assistant', txt('ok'), 1, 'end_turn'),
                           title('Fix TOKEN=FAKEtitle99 deploy')])
N[0] = 0
w('redact/r_plain.jsonl', [cc('user', 'please read the notes in docs/README.md and fix the build', 0),
                           cc('assistant', txt('ok'), 1, 'end_turn')])
# a first word that is itself a token
N[0] = 0
hr = [cc('user', 'go', 0)]
for k, cmd in enumerate(['ghp_FAKEtoken123 x', 'AKIAFAKEFAKEFAKE12 x', './deploy-sk-ant-FAKE0123', 'git status']):
    hr += [cc('assistant', use('t%d' % k, 'Bash', command=cmd), 1 + 2 * k), cc('user', res('t%d' % k), 2 + 2 * k)]
cw('x_heads_token', hr + [cc('assistant', txt('ok'), 99, 'end_turn')])

# end states the five rules mislabel
N[0] = 0
cw('x_reject', [cc('user', 'go', 0), cc('assistant', use('c1', 'Bash', command='rm x'), 1),
                cc('user', res('c1', "The user doesn't want to proceed with this tool use.", True), 2),
                cc('user', txt('[Request interrupted by user for tool use]'), 3)])
def attach(t, **att):
    N[0] += 1
    return {'type': 'attachment', 'uuid': 'u%d' % N[0], 'timestamp': ts(t), 'isSidechain': False, 'attachment': att}
N[0] = 0
cw('x_stophook', [cc('user', 'go', 0), cc('assistant', txt('done'), 1, 'end_turn'),
                  attach(2, type='hook_non_blocking_error', hookName='Stop', hookEvent='Stop', stderr='boom', exitCode=1)])
N[0] = 0
cw('x_apierror', [cc('user', 'go', 0), cc('assistant', txt('done'), 1, 'end_turn'),
                  {'type': 'assistant', 'uuid': 'ua', 'timestamp': ts(2), 'isSidechain': False, 'isApiErrorMessage': True,
                   'apiErrorStatus': 500, 'message': {'role': 'assistant', 'model': '<synthetic>', 'content': txt('API Error: 500')}}])
pw('x_aborted', pi('x_aborted', pu, {'role': 'assistant', 'stopReason': 'aborted', 'model': 'pm', 'content': txt('part')}))
N[0] = 0
cw('x_retry_open', [cc('user', 'go', 0), cc('assistant', use('c1', 'Bash', command='false'), 1),
                    cc('user', res('c1', 'failed', True), 2), cc('assistant', use('c2', 'Bash', command='false'), 3)])
N[0] = 0
cw('x_parallel_open', [cc('user', 'go', 0),
                       cc('assistant', use('c1', 'Bash', command='false') + use('c2', 'Bash', command='sleep 9'), 1),
                       cc('user', res('c1', 'failed', True), 2)])
N[0] = 0
cw('x_sidechain', [cc('user', 'go', 0), cc('assistant', use('c1', 'Task', prompt='look'), 1),
                   cc('user', 'task text', 2, side=True), cc('assistant', txt('found it'), 3, 'end_turn', side=True)])
# a log that is good except for a cut last line
N[0] = 0
body = ''.join(json.dumps(r) + '\n' for r in [cc('user', 'go', 0), cc('assistant', txt('done'), 1, 'end_turn')])
wraw('claude/x_cutlast.jsonl', body + '{"type": "user", "mess')

# files that no reader can read, beside a good one
N[0] = 0
w('bad/ok.jsonl', [cc('user', 'go', 0), cc('assistant', txt('done'), 1, 'end_turn')])
wraw('bad/garbage.jsonl', 'hello\n')
wraw('bad/cut.jsonl', '{"type": "user", "mess')
wraw('bad/zero.jsonl', '')
IMG = {'type': 'image', 'source': {'type': 'base64', 'media_type': 'image/png', 'data': 'AAAA'}}
# turns are messages, not content parts; the first request is the first text part
N[0] = 0
cw('x_parts', [cc('user', [IMG, txt('look at this')[0], IMG], 0),
               cc('assistant', txt('one') + txt('two'), 1, 'end_turn')])

