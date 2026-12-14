# The 10,000 users of bench/vsruby's Rails seed, in SQLite, for the Axum and Express servers. usage: python3 seed.py DB
import sqlite3, sys
c = sqlite3.connect(sys.argv[1])
c.execute("CREATE TABLE IF NOT EXISTS users (id INTEGER PRIMARY KEY, name TEXT, email TEXT, created INTEGER)")
c.executemany("INSERT OR REPLACE INTO users VALUES (?,?,?,?)", [(i, f"user{i}", f"user{i}@example.com", 1700000000 + i) for i in range(1, 10001)])
c.commit()
