# Wycheproof (C2SP) JSON vectors to the line format tests/foreign-check.c reads, for the primitives behind
# src/foreign.c.  Run with python3 -I tests/wycheproof.py DIR/testvectors_v1 > OUT (make foreign-check does).
import json, os, sys
D = sys.argv[1]
def h(x): return x if x else '-'
def load(n): return json.load(open(os.path.join(D, n)))
out = []
def emit(*f): out.append(' '.join(str(x) for x in f))
for g in load('aes_gcm_test.json')['testGroups']:
    if g['ivSize'] == 96 and g['tagSize'] == 128 and g['keySize'] in (128, 256):
        for t in g['tests']: emit('gcm', t['tcId'], t['result'], h(t['key']), h(t['iv']), h(t['aad']), h(t['msg']), h(t['ct']), h(t['tag']))
for g in load('hmac_sha256_test.json')['testGroups']:
    if g['tagSize'] == 256:
        for t in g['tests']: emit('hmac', t['tcId'], t['result'], h(t['key']), h(t['msg']), h(t['tag']))
for hl, f in ((32, 'hkdf_sha256_test.json'), (48, 'hkdf_sha384_test.json')):
    for g in load(f)['testGroups']:
        for t in g['tests']: emit('hkdf%d' % hl, t['tcId'], t['result'], h(t['ikm']), h(t['salt']), h(t['info']), t['size'], h(t['okm']))
for cv, f in ((0, 'ecdsa_secp256r1_sha256_p1363_test.json'), (1, 'ecdsa_secp384r1_sha384_p1363_test.json')):
    for g in load(f)['testGroups']:
        for t in g['tests']: emit('ecdsa%d' % cv, t['tcId'], t['result'], g['publicKey']['uncompressed'], h(t['msg']), h(t['sig']))
for g in load('ecdh_secp256r1_ecpoint_test.json')['testGroups']:
    for t in g['tests']: emit('ecdh', t['tcId'], t['result'], ','.join(t['flags']) or '-', h(t['public']), h(t['private']), h(t['shared']))
for bits in (2048, 3072, 4096):
    for hl, hn in ((32, 'sha256'), (48, 'sha384'), (64, 'sha512')):
        f = 'rsa_signature_%d_%s_test.json' % (bits, hn)
        if not os.path.exists(os.path.join(D, f)): continue
        for g in load(f)['testGroups']:
            for t in g['tests']: emit('rsa%d' % hl, t['tcId'], t['result'], g['publicKey']['modulus'], g['publicKey']['publicExponent'], h(t['msg']), h(t['sig']))
for g in load('ed25519_test.json')['testGroups']:
    for t in g['tests']: emit('ed25519', t['tcId'], t['result'], g['publicKey']['pk'], h(t['msg']), h(t['sig']))
print('\n'.join(out))
