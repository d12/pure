# perf check: 2000 waitlisted bookings on one slot, then cancel the confirmed one
import os, sys, time, json, signal
sys.argv = ['x']; exec(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'test.py')).read().split("shutil.rmtree")[0])
shutil.rmtree(DATA, ignore_errors=True); os.makedirs(DATA); p = start()
try:
    NOW = {'X-Now': '2025-03-01T00:00:00Z'}
    req('POST', '/rooms', {'name': 'G', 'tz': '+00:00', 'open': '00:00', 'close': '24:00', 'days': ['mon','tue','wed','thu','fri','sat','sun']}, tok=ADMIN)
    toks = [req('POST', '/users', {'name': 'u%d' % i})[1]['token'] for i in range(10)]
    t0 = time.time()
    for i in range(2000):
        s, j, _ = req('POST', '/bookings', dict(room_id=1, start='2025-03-10T10:00:00Z', end='2025-03-10T11:00:00Z', waitlist=True), tok=toks[i % 10], headers=NOW)
        assert s == 201, j
    print('2000 creates', time.time() - t0)
    for path in ['/bookings?limit=100', '/rooms/1/availability?date=2025-03-10']:
        t0 = time.time(); s, j, _ = req('GET', path, tok=ADMIN); print(path, s, time.time() - t0)
    t0 = time.time(); s, j, _ = req('POST', '/bookings/1/cancel', tok=toks[0], headers=NOW); print('cancel', s, time.time() - t0)
    t0 = time.time(); s, j, _ = req('POST', '/bookings', dict(room_id=1, start='2025-03-10T10:00:00Z', end='2025-03-10T11:00:00Z', waitlist=True), tok=toks[3], headers=NOW); print('create', s, time.time() - t0)
finally:
    p.send_signal(signal.SIGTERM); p.wait(10)
