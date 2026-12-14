#!/usr/bin/env python3
# Seal or unseal evals/hidden/ (the evaluation tests and reference solutions) as evals/hidden.sealed.
#   python3 evals/seal.py seal     # after editing evals/hidden/: writes hidden.sealed (commit it; hidden/ is ignored)
#   python3 evals/seal.py unseal   # writes evals/hidden/ back for editing
# This is obfuscation, not security: it keeps the cases out of grep, file listings and casual reading. The key is
# here because builders never see this directory (their workspaces leave evals/ out; see evals/README.md).
import hashlib, io, os, sys, tarfile

KEY = b"pure-evals/hidden/v1"
HERE = os.path.dirname(os.path.abspath(__file__))

def stream(data):
    out = bytearray(len(data))
    for i in range(0, len(data), 32):
        k = hashlib.sha256(KEY + i.to_bytes(8, "little")).digest()
        for j, b in enumerate(data[i:i + 32]): out[i + j] = b ^ k[j]
    return bytes(out)

def seal(src=os.path.join(HERE, "hidden"), dst=os.path.join(HERE, "hidden.sealed")):
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w:gz") as t:
        for d, dirs, fs in os.walk(src):
            dirs[:] = sorted(x for x in dirs if x not in ("__pycache__", "node_modules", "target"))
            for f in sorted(fs):
                p = os.path.join(d, f); ti = t.gettarinfo(p, os.path.relpath(p, src)); ti.mtime = 0; ti.uid = ti.gid = 0; ti.uname = ti.gname = ""
                with open(p, "rb") as fh: t.addfile(ti, fh)
    open(dst, "wb").write(b"PURE-EVAL-SEALED\n" + stream(buf.getvalue()))

def unseal(src=os.path.join(HERE, "hidden.sealed"), dst=os.path.join(HERE, "hidden")):
    data = open(src, "rb").read()
    assert data.startswith(b"PURE-EVAL-SEALED\n"), "not a sealed file"
    with tarfile.open(fileobj=io.BytesIO(stream(data[17:])), mode="r:gz") as t:
        t.extractall(dst, filter="data")

if __name__ == "__main__":
    {"seal": seal, "unseal": unseal}[sys.argv[1]]()
