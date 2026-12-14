# Speed kernels, the same algorithms as kernels.pure.
import sys, time
def nested(n):
    a = 0
    for i in range(n):
        b = 0
        for j in range(n): b += (i * j) ^ (i + j)
        a += b
    return a
def is_prime(n):
    if n <= 1: return 0
    d = 2
    while d * d <= n:
        if n % d == 0: return 0
        d += 1
    return 1
def primes(n): return sum(is_prime(i) for i in range(n))
def c8(x): return (x * 3) ^ 5
def c7(x): return c8(x) + 1
def c6(x): return c7(x) + 1
def c5(x): return c6(x) + 1
def c4(x): return c5(x) + 1
def c3(x): return c4(x) + 1
def c2(x): return c3(x) + 1
def c1(x): return c2(x) + 1
def chain(n):
    s = 0
    for i in range(n): s += c1(i)
    return s
def collatz_len(x):
    s = 0
    while x > 1 and s < 1000:
        x = 3 * x + 1 if x & 1 else x >> 1
        s += 1
    return s
def collatz(n):
    s = 0
    for k in range(1, n): s += collatz_len(k)
    return s
# strings: the build is an interpreted loop; upper and count are the C-implemented built-ins Python code would use
def strings(n): return bytes(97 + i % 26 for i in range(n)).upper().count(b'A')
k, n = sys.argv[1], int(sys.argv[2])
for _ in range(40): globals()[k](50)  # warm-up, as in the Ruby and Node versions
t = time.perf_counter(); r = globals()[k](n); t = time.perf_counter() - t
print(f"{r}\t{t * 1e3:.3f}")
