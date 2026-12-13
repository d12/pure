// Speed kernels, the same algorithms as kernels.pure. Values stay below 2^53, and xor operands below 2^31.
function nested(n) { let a = 0; for (let i = 0; i < n; i++) { let b = 0; for (let j = 0; j < n; j++) b += (i * j) ^ (i + j); a += b; } return a; }
function is_prime(n) { if (n <= 1) return 0; for (let d = 2; d * d <= n; d++) if (n % d === 0) return 0; return 1; }
function primes(n) { let c = 0; for (let i = 0; i < n; i++) c += is_prime(i); return c; }
function c8(x) { return (x * 3) ^ 5; }
function c7(x) { return c8(x) + 1; }
function c6(x) { return c7(x) + 1; }
function c5(x) { return c6(x) + 1; }
function c4(x) { return c5(x) + 1; }
function c3(x) { return c4(x) + 1; }
function c2(x) { return c3(x) + 1; }
function c1(x) { return c2(x) + 1; }
function chain(n) { let s = 0; for (let i = 0; i < n; i++) s += c1(i); return s; }
function collatz_len(x) { let s = 0; while (x > 1 && s < 1000) { x = x % 2 === 1 ? 3 * x + 1 : x / 2; s++; } return s; }
function collatz(n) { let s = 0; for (let k = 1; k < n; k++) s += collatz_len(k); return s; }
function strings(n) {
  const s = Buffer.allocUnsafe(n), u = Buffer.allocUnsafe(n); let c = 0;
  for (let i = 0; i < n; i++) s[i] = 97 + i % 26;
  for (let i = 0; i < n; i++) u[i] = s[i] >= 97 && s[i] <= 122 ? s[i] - 32 : s[i];
  for (let i = 0; i < n; i++) c += u[i] === 65;
  return c;
}
const [k, n] = [process.argv[2], Number(process.argv[3])];
const K = { nested, primes, chain, collatz, strings };
for (let i = 0; i < 40; i++) K[k](50); // warm-up, as in the Ruby and Python versions
const t = process.hrtime.bigint(); const r = K[k](n); const ms = Number(process.hrtime.bigint() - t) / 1e6;
console.log(`${r}\t${ms.toFixed(3)}`);
