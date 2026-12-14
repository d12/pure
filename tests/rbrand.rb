#!/usr/bin/env ruby
# lib/rbrand.pure against Ruby's own Random: random seeds (small, negative, 64-bit, multi-word bignums) and random
# sequences of rand, rand(n), rand(a..b), rand(a...b), float ranges, shuffle and sample, every result compared as text.
#   ruby tests/rbrand.rb        (from the repo root, after make)
require "tempfile"
prog = <<~PURE
  ; load: lib/bytes.pure lib/text.pure lib/sys.pure lib/rbrand.pure
  (rec rt.in (stdin bytes)) (rec rt.out (out bytes) (code int))
  (rec rt.st (g rbrand.gen) (out bytes))
  (def rt.int ((s bytes)) (bytes.parse-int s))
  (def rt.op ((st rt.st) (w (arr bytes))) rt.st (let g (. rt.st g st) (let o (get w 0 "")
    (if (bytes.eq o "f") (let d (rbrand.float g) (new rt.st (. rbrand.draw g d) (f->bytes (. rbrand.draw f d))))
      (if (bytes.eq o "i") (let d (rbrand.int g (rt.int (get w 1 ""))) (new rt.st (. rbrand.draw g d) (bytes.format-int (. rbrand.draw v d))))
        (if (bytes.eq o "r") (let d (rbrand.range g (rt.int (get w 1 "")) (rt.int (get w 2 ""))) (new rt.st (. rbrand.draw g d) (bytes.format-int (. rbrand.draw v d))))
          (if (bytes.eq o "x") (let d (rbrand.frange g (bytes->f (get w 1 "") 0.0) (bytes->f (get w 2 "") 0.0)) (new rt.st (. rbrand.draw g d) (f->bytes (. rbrand.draw f d))))
            (if (bytes.eq o "y") (let d (rbrand.frange-excl g (bytes->f (get w 1 "") 0.0) (bytes->f (get w 2 "") 0.0)) (new rt.st (. rbrand.draw g d) (f->bytes (. rbrand.draw f d))))
              (if (bytes.eq o "s") (let p (rbrand.shuffle g (rt.int (get w 1 ""))) (new rt.st (. rbrand.perm g p) (let a (. rbrand.perm p p) (text.join (arr (len a) i (bytes.format-int (get a i 0))) ","))))
                (let d (rbrand.sample g (rt.int (get w 1 ""))) (new rt.st (. rbrand.draw g d) (bytes.format-int (. rbrand.draw v d)))))))))))))
  (def rt.line ((l bytes)) bytes (let parts (text.split l ";") (let ws (text.split (get parts 0 "") ",")
    (let g (rbrand.new-words (arr (len ws) i (rt.int (get ws i "")))) (let n (len parts)
      (. rt.st out (for k 1 n st (new rt.st g "") (let r (rt.op st (sys.words (get parts k "")))
        (new rt.st (. rt.st g r) (bytes.concat (. rt.st out st) (bytes.concat (if (== k 1) "" " ") (. rt.st out r))))))))))))
  (def rt.main ((x rt.in)) rt.out (let ls (sys.lines (. rt.in stdin x)) (new rt.out (text.join (arr (len ls) i (rt.line (get ls i ""))) "\\n") 0)))
PURE
srand(2026)
cases = 400.times.map do
  seed = [rand(100), -rand(10**6), rand(2**31), rand(2**32), rand(2**48), rand(2**64), rand(2**100), rand(2**200), 2**32 + rand(2**32), 2**96 + rand(2**64)].sample
  words = []; a = seed.abs; (words << (a & 0xffffffff); a >>= 32) while a > 0; words = [0] if words.empty?
  r = Random.new(seed); ops = []; out = []
  rand(1..12).times do
    case rand(7)
    when 0 then ops << "f"; out << r.rand.to_s
    when 1 then n = [rand(1..10), rand(1..10**6), rand(1..2**40), rand(1..2**62)].sample; ops << "i #{n}"; out << r.rand(n).to_s
    when 2 then a = rand(-100..100); b = a + [rand(0..10), rand(0..2**33)].sample; ops << "r #{a} #{b}"; out << r.rand(a..b).to_s
    when 3 then a = rand(-5.0..5.0); b = a + rand(0.0..3.0); ops << "x #{a} #{b}"; out << r.rand(a..b).to_s
    when 4 then a = rand(-5.0..5.0); b = a + rand(0.01..3.0); ops << "y #{a} #{b}"; out << r.rand(a...b).to_s
    when 5 then n = rand(1..12); ops << "s #{n}"; out << (0...n).to_a.shuffle(random: r).join(",")
    else n = rand(1..50); ops << "m #{n}"; out << (0...n).to_a.sample(random: r).to_s
    end
  end
  ["#{words.join(",")};#{ops.join(";")}", out.join(" ")]
end
f = Tempfile.new(["rbrand", ".pure"]); f.write(prog); f.close
got = IO.popen(["build/pure", "run", f.path, "rt.main"], "r+") { |io| io.write(cases.map(&:first).join("\n")); io.close_write; io.read }.split("\n")
bad = 0
cases.zip(got).each { |(input, want), g| next if want == g; bad += 1; puts "#{input}\n  ruby: #{want}\n  pure: #{g}" if bad <= 3 }
puts "rbrand: #{cases.size} seeds, #{cases.sum { |c, _| c.count(";") }} draws, #{bad} differ from Ruby #{RUBY_VERSION}"
exit(bad.zero? ? 0 : 1)
