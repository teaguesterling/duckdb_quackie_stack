# writes the synthetic logs of test/sql/pending.test
import json, os
root = 'test/data/pending'
def w(path, recs):
    p = os.path.join(root, path)
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, 'w') as f:
        f.write(''.join(json.dumps(r) + '\n' for r in recs))
TS = '2026-01-01T00:00:%02dZ'
n = [0]
def cc(role, content, stop=None, side=False):
    n[0] += 1
    m = {'role': role, 'content': content}
    if stop:
        m.update(stop_reason=stop, id='m%d' % n[0], model='x')
    r = {'type': role, 'uuid': 'u%d' % n[0], 'timestamp': TS % n[0], 'isSidechain': side, 'message': m}
    if role == 'user' and isinstance(content, str):
        r['origin'] = {'kind': 'human'}
    return r
def use(i, cmd, kind='tool_use'):
    return [{'type': kind, 'id': i, 'name': 'Bash', 'input': {'command': cmd}}]
def res(i):
    return [{'type': 'tool_result', 'tool_use_id': i, 'content': 'ok'}]
def txt(t):
    return [{'type': 'text', 'text': t}]
def new(*a):
    n[0] = 0
for name, make in {
    'done': lambda: [cc('user', 'go'), cc('assistant', use('c1', 'ls'), 'tool_use'), cc('user', res('c1'))],
    'open': lambda: [cc('user', 'go'), cc('assistant', txt('done'), 'end_turn'), cc('user', 'again'),
                     cc('assistant', txt('running'), 'tool_use'), cc('assistant', use('c2', 'sleep 9'), 'tool_use')],
    'closed': lambda: [cc('user', 'go'), cc('assistant', use('c3', 'crash'), 'tool_use'),
                       cc('assistant', txt('went on'), 'end_turn')],
    # as cof: a sidechain record and a server_tool_use are not open calls, and a sidechain turn end closes nothing
    'other': lambda: [cc('user', 'go'), cc('assistant', use('c4', 'main'), 'tool_use'),
                      cc('assistant', use('s1', 'side'), 'tool_use', side=True),
                      cc('assistant', txt('side done'), 'end_turn', side=True),
                      cc('assistant', use('srv1', 'q', 'server_tool_use'), 'tool_use')],
}.items():
    new(); w('claude/%s.jsonl' % name, make())
new(); w('claude/open/subagents/agent-a1.jsonl',
         [cc('user', 'task', side=True), cc('assistant', use('c5', 'in sub'), 'tool_use', side=True)])

def pi(sid, *msgs):
    out = [{'type': 'session', 'version': 3, 'id': sid, 'cwd': '/w'}]
    for k, m in enumerate(msgs, 1):
        out.append({'type': 'message', 'id': 'e%d' % k, 'parentId': None, 'timestamp': TS % k, 'message': m})
    return out
u = {'role': 'user', 'content': 'go'}
def call(i, cmd):
    return {'role': 'assistant', 'stopReason': 'toolUse',
            'content': [{'type': 'toolCall', 'id': i, 'name': 'bash', 'arguments': {'command': cmd}}]}
stop = {'role': 'assistant', 'stopReason': 'stop', 'content': txt('went on')}
w('pi/done.jsonl', pi('pi-done', u, call('p1', 'ls'), {'role': 'toolResult', 'toolCallId': 'p1', 'toolName': 'bash', 'content': txt('ok')}))
w('pi/open.jsonl', pi('pi-open', u, stop, u, call('p2', 'sleep 9')))
w('pi/closed.jsonl', pi('pi-closed', u, call('p3', 'crash'), stop))

def agy(sid, *steps):
    # step_index must be the first key: agy writes it first, and the result pairing looks for it
    out = [dict({'step_index': k, 'source': 'MODEL', 'type': 'PLANNER_RESPONSE', 'created_at': TS % k}, **s)
           for k, s in enumerate(steps)]
    w('agy/brain/%s/.system_generated/logs/transcript.jsonl' % sid, out)
au = {'source': 'USER_EXPLICIT', 'type': 'USER_INPUT', 'content': 'go'}
def acall(cmd):
    return {'tool_calls': [{'name': 'run_command', 'args': {'command': cmd}}]}
said = {'content': 'went on'}
agy('done', au, acall('ls'), {'type': 'GENERIC', 'content': 'ok'})
agy('open', au, said, au, acall('sleep 9'))
agy('closed', au, acall('crash'), said)
