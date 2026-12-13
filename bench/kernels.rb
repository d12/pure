# Speed kernels, the same algorithms as kernels.pure.
def nested(n) a = 0; i = 0; while i < n; b = 0; j = 0; while j < n; b += (i * j) ^ (i + j); j += 1; end; a += b; i += 1; end; a end
def is_prime(n) return 0 if n <= 1; d = 2; while d * d <= n; return 0 if n % d == 0; d += 1; end; 1 end
def primes(n) c = 0; i = 0; while i < n; c += is_prime(i); i += 1; end; c end
def c8(x) (x * 3) ^ 5 end
def c7(x) c8(x) + 1 end
def c6(x) c7(x) + 1 end
def c5(x) c6(x) + 1 end
def c4(x) c5(x) + 1 end
def c3(x) c4(x) + 1 end
def c2(x) c3(x) + 1 end
def c1(x) c2(x) + 1 end
def chain(n) s = 0; i = 0; while i < n; s += c1(i); i += 1; end; s end
def collatz_len(x) s = 0; while x > 1 && s < 1000; x = x.odd? ? 3 * x + 1 : x >> 1; s += 1; end; s end
def collatz(n) s = 0; k = 1; while k < n; s += collatz_len(k); k += 1; end; s end
# strings: the build is an interpreted loop; upcase and count are the C-implemented built-ins Ruby code would use
def strings(n) Array.new(n) { |i| 97 + i % 26 }.pack('C*').upcase.count('A') end
k, n = ARGV[0], ARGV[1].to_i
40.times { send(k, 50) } # warm-up: YJIT compiles a method after 30 calls and has no on-stack replacement
t = Process.clock_gettime(Process::CLOCK_MONOTONIC); r = send(k, n); t = Process.clock_gettime(Process::CLOCK_MONOTONIC) - t
puts "#{r}\t#{format('%.3f', t * 1e3)}"
