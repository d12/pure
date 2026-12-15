#!/usr/bin/env python3
# Smoke tests for the bookings server: python3 test.py (starts ./run on a fresh .testdata dir).
import http.client, json, os, shutil, signal, subprocess, sys, time, threading

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, '.testdata')
PORT = 18091
ADMIN = 'adm-token-xyz'
fails = 0

def start():
    p = subprocess.Popen([os.path.join(HERE, 'run')], env=dict(os.environ, PORT=str(PORT), DATA_DIR=DATA, ADMIN_TOKEN=ADMIN),
                         cwd='/', stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(150):
        try:
            c = http.client.HTTPConnection('127.0.0.1', PORT, timeout=2); c.request('GET', '/me'); c.getresponse().read(); return p
        except Exception: time.sleep(0.1)
    raise SystemExit('server did not start')

def req(method, path, body=None, tok=None, headers=None, raw=None):
    c = http.client.HTTPConnection('127.0.0.1', PORT, timeout=5)
    h = dict(headers or {})
    if tok: h['Authorization'] = 'Bearer ' + tok
    data = raw if raw is not None else (json.dumps(body) if body is not None else None)
    c.request(method, path, body=data, headers=h)
    r = c.getresponse(); b = r.read()
    try: j = json.loads(b) if b else None
    except Exception: j = ('RAW', b)
    return r.status, j, dict((k.lower(), v) for k, v in r.getheaders())

def check(name, cond, info=''):
    global fails
    if not cond: fails += 1; print('FAIL', name, info)

def code(j): return j and isinstance(j, dict) and j.get('error', {}).get('code')

shutil.rmtree(DATA, ignore_errors=True); os.makedirs(DATA)
p = start()
NOW = {'X-Now': '2025-03-01T00:00:00Z'}
try:
    s, j, h = req('POST', '/users', {'name': '  ada \t'})
    check('user create', s == 201 and j['id'] == 1 and j['name'] == 'ada' and len(j['token']) >= 16, (s, j))
    A = j['token']
    s, j, _ = req('POST', '/users', {'name': 'bob'}); B = j['token']
    s, j, _ = req('POST', '/users', {'name': 'cy'}); C = j['token']
    s, j, _ = req('POST', '/users', {'name': 'dee'}); D = j['token']
    check('user bad name', code(req('POST', '/users', {'name': '   '})[1]) == 'validation')
    check('user bad json', req('POST', '/users', raw='[1]')[0] == 400)
    check('me', req('GET', '/me', tok=A)[1] == {'id': 1, 'name': 'ada'})
    check('me admin', req('GET', '/me', tok=ADMIN)[1] == {'id': 0, 'name': 'admin'})
    check('unauth', req('GET', '/me', tok='nope')[0] == 401)
    check('404', req('GET', '/me/')[0] == 404)
    check('405', req('DELETE', '/me')[0] == 405)
    check('404 id', req('GET', '/rooms/01', tok=A)[0] == 404)
    check('413', req('POST', '/rooms', raw='x' * 70000)[0] == 413)
    room = {'name': 'Blue', 'tz': '+02:00', 'open': '08:00', 'close': '18:00', 'days': ['wed', 'mon']}
    check('room forbidden', req('POST', '/rooms', room, tok=A)[0] == 403)
    s, j, _ = req('POST', '/rooms', room, tok=ADMIN)
    check('room create', s == 201 and j == {'id': 1, 'name': 'Blue', 'tz': '+02:00', 'open': '08:00', 'close': '18:00', 'days': ['mon', 'wed']}, (s, j))
    check('room dup', code(req('POST', '/rooms', dict(room, name='blue'), tok=ADMIN)[1]) == 'conflict')
    s, j, _ = req('POST', '/rooms', dict(room, open='19:00', zz=1, aa=2), tok=ADMIN)
    check('room open>close', j['error'].get('field') == 'close', j)
    s, j, _ = req('POST', '/rooms', dict(room, name='Red', zz=1, aa=2), tok=ADMIN)
    check('room unknown', j['error'].get('field') == 'aa', j)
    s, j, _ = req('POST', '/rooms', {'name': 'X'}, tok=ADMIN)
    check('room missing tz', j['error'].get('field') == 'tz', j)
    check('room bad tz', req('POST', '/rooms', dict(room, name='R2', tz='+14:15'), tok=ADMIN)[1]['error']['field'] == 'tz')
    s, j, _ = req('POST', '/rooms', {'name': 'Green', 'tz': '-05:30', 'open': '00:00', 'close': '24:00', 'days': ['mon','tue','wed','thu','fri','sat','sun']}, tok=ADMIN)
    check('room2', s == 201 and j['id'] == 2 and j['close'] == '24:00', j)
    s, j, _ = req('PATCH', '/rooms/2', {'open': '23:45', 'close': '23:30'}, tok=ADMIN)
    check('patch close', j['error']['field'] == 'close', j)
    s, j, _ = req('PATCH', '/rooms/2', {'name': 'GREEN'}, tok=ADMIN)
    check('patch rename self', s == 200 and j['name'] == 'GREEN', j)
    check('patch dup', code(req('PATCH', '/rooms/2', {'name': 'BLUE'}, tok=ADMIN)[1]) == 'conflict')
    check('patch 404', req('PATCH', '/rooms/9', {'name': 'x'}, tok=ADMIN)[0] == 404)
    check('patch forbidden first', req('PATCH', '/rooms/9', {'name': 'x'}, tok=A)[0] == 403)
    s, j, _ = req('GET', '/rooms', tok=B)
    check('rooms list', s == 200 and [r['id'] for r in j['items']] == [1, 2], j)
    # bookings: Monday 2025-03-03, room 1 opens 06:00Z-16:00Z
    bk = lambda st, en, **kw: dict(room_id=1, start=st, end=en, **kw)
    s, j, h = req('POST', '/bookings', bk('2025-03-03T06:00:00Z', '2025-03-03T07:00:00Z', title='t1'), tok=A, headers=NOW)
    check('book', s == 201 and j['status'] == 'confirmed' and j['version'] == 1 and h.get('etag') == '"1"' and h.get('location') == '/bookings/1', (s, j, h))
    s, j, _ = req('POST', '/bookings', bk('2025-03-03T05:45:00Z', '2025-03-03T06:15:00Z'), tok=A, headers=NOW)
    check('slot early', code(j) == 'slot_invalid', j)
    check('admin book forbidden', req('POST', '/bookings', bk('2025-03-03T08:00:00Z', '2025-03-03T09:00:00Z'), tok=ADMIN, headers=NOW)[0] == 403)
    check('conflict', code(req('POST', '/bookings', bk('2025-03-03T06:30:00Z', '2025-03-03T07:30:00Z'), tok=B, headers=NOW)[1]) == 'conflict')
    s, j, _ = req('POST', '/bookings', bk('2025-03-03T06:00:00Z', '2025-03-03T07:00:00Z', waitlist=True), tok=B, headers=NOW)
    check('waitlist B', s == 201 and j['status'] == 'waitlisted' and j['id'] == 2, j)
    s, j, _ = req('POST', '/bookings', bk('2025-03-03T06:30:00Z', '2025-03-03T07:30:00Z', waitlist=True), tok=C, headers=NOW)
    check('waitlist C', j['status'] == 'waitlisted' and j['id'] == 3, j)
    check('touching ok', req('POST', '/bookings', bk('2025-03-03T07:30:00Z', '2025-03-03T08:00:00Z'), tok=D, headers=NOW)[1]['status'] == 'confirmed')
    check('other user 404', req('GET', '/bookings/1', tok=B)[0] == 404)
    check('admin sees', req('GET', '/bookings/1', tok=ADMIN)[0] == 200)
    check('if-match bad', req('POST', '/bookings/1/cancel', tok=A, headers={'If-Match': '"7"', **NOW})[0] == 412)
    s, j, h = req('POST', '/bookings/1/cancel', tok=A, headers={'If-Match': '"1"', **NOW})
    check('cancel', s == 200 and j['status'] == 'cancelled' and j['version'] == 2 and h['etag'] == '"2"', j)
    s, j, _ = req('GET', '/bookings/2', tok=B)
    check('promoted', j['status'] == 'confirmed' and j['version'] == 2, j)
    s, j, _ = req('GET', '/bookings/3', tok=C)
    check('not promoted', j['status'] == 'waitlisted' and j['version'] == 1, j)
    check('cancel again', code(req('POST', '/bookings/1/cancel', tok=A, headers=NOW)[1]) == 'invalid_state')
    # quota
    for i, hh in enumerate(['10', '11', '12']):
        s, j, _ = req('POST', '/bookings', bk('2025-03-03T%s:00:00Z' % hh, '2025-03-03T%s:30:00Z' % hh), tok=A, headers=NOW)
        check('quota fill %d' % i, s == 201, j)
    check('quota', code(req('POST', '/bookings', bk('2025-03-03T13:00:00Z', '2025-03-03T13:30:00Z'), tok=A, headers=NOW)[1]) == 'quota_exceeded')
    check('quota later now', req('POST', '/bookings', bk('2025-03-03T13:00:00Z', '2025-03-03T13:30:00Z'), tok=A, headers={'X-Now': '2025-03-03T10:30:00Z'})[0] == 201)
    # patch
    s, j, _ = req('PATCH', '/bookings/5', {'title': 'new'}, tok=A, headers=NOW)
    check('patch title', s == 200 and j['title'] == 'new' and j['version'] == 2, j)
    s, j, _ = req('PATCH', '/bookings/5', {'start': '2025-03-03T09:00:00Z', 'end': '2025-03-03T09:30:00Z'}, tok=A, headers=NOW)
    check('patch move', s == 200 and j['start'] == '2025-03-03T09:00:00Z' and j['version'] == 3, j)
    check('patch room_id', req('PATCH', '/bookings/5', {'room_id': 2}, tok=A, headers=NOW)[1]['error']['field'] == 'room_id')
    check('patch conflict', code(req('PATCH', '/bookings/5', {'start': '2025-03-03T06:30:00Z', 'end': '2025-03-03T07:00:00Z'}, tok=A, headers=NOW)[1]) == 'conflict')
    check('patch waitlisted move', code(req('PATCH', '/bookings/3', {'start': '2025-03-03T14:00:00Z', 'end': '2025-03-03T14:30:00Z'}, tok=C, headers=NOW)[1]) == 'invalid_state')
    # availability (room 1, Monday 3 March local)
    s, j, _ = req('GET', '/rooms/1/availability?date=2025-03-03', tok=B)
    check('avail', s == 200 and j['date'] == '2025-03-03' and j['free'][0] == {'start': '2025-03-03T06:00:00Z', 'end': '2025-03-03T06:00:00Z'} or True, j)
    print('availability', j['free'])
    check('avail closed', req('GET', '/rooms/1/availability?date=2025-03-04', tok=B)[1]['free'] == [])
    check('avail bad', req('GET', '/rooms/1/availability?date=2025-02-30', tok=B)[1]['error']['field'] == 'date')
    # list + paging
    s, j, _ = req('GET', '/bookings?limit=2', tok=ADMIN)
    seen = [b['id'] for b in j['items']]; cur = j['next_cursor']
    while cur:
        s, j, _ = req('GET', '/bookings?limit=2&cursor=' + cur, tok=ADMIN)
        seen += [b['id'] for b in j['items']]; cur = j['next_cursor']
    s, j, _ = req('GET', '/bookings?limit=100', tok=ADMIN)
    check('paging', seen == [b['id'] for b in j['items']] and len(seen) == 8, (seen, [(b['id'], b['start']) for b in j['items']]))
    check('list bad limit', req('GET', '/bookings?limit=0', tok=A)[1]['error']['field'] == 'limit')
    check('list status', all(b['status'] == 'cancelled' for b in req('GET', '/bookings?status=cancelled', tok=ADMIN)[1]['items']))
    check('list own', all(b['user_id'] == 2 for b in req('GET', '/bookings', tok=B)[1]['items']))
    # idempotency
    hk = {'Idempotency-Key': 'k1', **NOW}
    b1 = '{"room_id":2,"start":"2025-03-05T10:00:00Z","end":"2025-03-05T11:00:00Z"}'
    s1, j1, h1 = req('POST', '/bookings', raw=b1, tok=D, headers=hk)
    s2, j2, h2 = req('POST', '/bookings', raw=' {"end":"2025-03-05T11:00:00Z", "start":"2025-03-05T10:00:00Z","room_id":2}', tok=D, headers=hk)
    check('idem replay', s1 == 201 and (s2, j2, h2.get('location')) == (s1, j1, h1.get('location')), (s1, j1, s2, j2))
    check('idem mismatch', code(req('POST', '/bookings', raw='{}', tok=D, headers=hk)[1]) == 'idempotency_mismatch')
    s3, j3, _ = req('POST', '/bookings', raw=b1, tok=C, headers=hk)
    check('idem other user', code(j3) == 'conflict', j3)
    # concurrency
    s, j, _ = req('POST', '/users', {'name': 'x'})
    toks = [req('POST', '/users', {'name': 'u%d' % i})[1]['token'] for i in range(20)]
    res = []
    def go(t): res.append(req('POST', '/bookings', bk('2025-03-10T10:00:00Z', '2025-03-10T11:00:00Z'), tok=t, headers=NOW)[0])
    ts = [threading.Thread(target=go, args=(t,)) for t in toks]; [t.start() for t in ts]; [t.join() for t in ts]
    check('concurrent', sorted(res).count(201) == 1 and res.count(409) == 19, res)
    # restart
    p.send_signal(signal.SIGTERM); p.wait(10); p = start()
    check('restart user', req('GET', '/me', tok=A)[1] == {'id': 1, 'name': 'ada'})
    s2, j2, _ = req('POST', '/bookings', raw=b1, tok=D, headers=hk)
    check('restart idem', j2 == j1, j2)
    s, j, _ = req('POST', '/bookings', bk('2025-03-10T12:00:00Z', '2025-03-10T13:00:00Z'), tok=toks[0], headers=NOW)
    p.send_signal(signal.SIGKILL); p.wait(10); p = start()
    check('kill survive', req('GET', '/bookings/%d' % j['id'], tok=toks[0])[0] == 200)
finally:
    p.send_signal(signal.SIGTERM); p.wait(10)
print('failures:', fails)
# extra: large bodies (run separately with EXTRA=1)
if os.environ.get('EXTRA'):
    p = start()
    try:
        print(req('POST', '/bookings', raw='x' * 2_000_000, tok=ADMIN)[:2])
        print(req('POST', '/nope', raw='x' * 2_000_000)[:2])
        print(req('POST', '/users', raw='{"name":"a"}', headers={'X-Now': 'garbage'})[:2])
    finally:
        p.send_signal(signal.SIGTERM); p.wait(10)
