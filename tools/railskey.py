#!/usr/bin/env python3
"""railskey.py SECRET_KEY_BASE_FILE SALT [--sha256] > KEY_FILE

The key Rails.application.key_generator derives for a salt (ActiveSupport::KeyGenerator: PBKDF2-HMAC over
secret_key_base, 1000 iterations, 64 bytes; SHA1 until config.load_defaults 7.0 switches key_generator_hash_digest_class
to SHA256). A Rails app's MessageVerifier for that salt signs with it, so `pure serve --key NAME=KEY_FILE` lets a port
verify links the Rails app signed and sign the same links (crux-app-pure rm.sign / rm.verified). The secret is read from a file
so it never appears in a command line; keep both files out of the repository."""
import hashlib, sys

if len(sys.argv) < 3:
    sys.exit(__doc__)
secret = open(sys.argv[1], "rb").read().strip()
sys.stdout.buffer.write(hashlib.pbkdf2_hmac("sha256" if "--sha256" in sys.argv[3:] else "sha1", secret, sys.argv[2].encode(), 1000, 64))
