# Checks lib/rx.pure against Ruby's own regular expressions (run from the repository root, after make):
#   ruby tests/rx.rb [CASES] [SEED]
# 1. every class (\p{...} by short and long name, POSIX brackets, \d \w \s \h and complements) on every code point;
# 2. \b's word characters on every code point;
# 3. CASES random patterns (literals, classes, groups, alternation, greedy/lazy/possessive and counted quantifiers,
#    lookaround, atomic groups, backreferences, anchors, flags) on random texts: the first match's group spans (bytes)
#    and the number of matches scan finds.  Patterns Ruby refuses are skipped.
# Needs the Unicode version Ruby uses to equal lib/ucatdata.pure's (15.0.0 for Ruby 3.3).
Encoding.default_external = Encoding::UTF_8
require 'tempfile'
CASES = (ARGV[0] || 3000).to_i
srand((ARGV[1] || 1).to_i)
PURE = File.expand_path('../build/pure', __dir__)
CHECK = File.expand_path('rx-check.pure', __dir__)
abort "Ruby's Unicode is #{RbConfig::CONFIG['UNICODE_VERSION']}" unless RbConfig::CONFIG['UNICODE_VERSION'] == File.read(File.expand_path('../lib/ucatdata.pure', __dir__))[/unicode \(\) bytes "([\d.]+)"/, 1]

def lit(s) = '"' + s.bytes.map { |b| b >= 32 && b < 127 && b != 34 && b != 92 ? b.chr : format('\\x%02x', b) }.join + '"'
def pure(defs, fn)
  defs += "(def rxc.data () bytes \"\")\n" unless defs.include?('rxc.data')
  defs += "(def rxc.classes () bytes \"\")\n" unless defs.include?('rxc.classes')
  f = Tempfile.new(['rxc', '.pure']); f.write(defs); f.close
  out = `#{PURE} run #{CHECK} #{f.path} #{fn} 2>/dev/null`
  raise "pure run failed" unless $?.success?
  out = out.lines.reject { |l| l.start_with?('load ') }.join.strip
  out = out[1...-1].gsub(/\\(x[0-9a-f]{2}|.)/) { |e| e[1] == 'x' ? e[2, 2].hex.chr : { 'n' => "\n", 't' => "\t", 'r' => "\r", '0' => "\0" }.fetch(e[1], e[1]) } if out.start_with?('"')
  out.b.force_encoding('UTF-8')
end

ALL = ((0..0xD7FF).to_a + (0xE000..0x10FFFF).to_a).pack('U*')
def ruby_ranges(re)
  runs = []
  ALL.scan(Regexp.new("(?:#{re.source})+", re.options)) { m = Regexp.last_match; runs << [m.begin(0), m.end(0)] }
  idx = ->(i) { i >= 0xD800 ? i + 0x800 : i }
  runs.flat_map { |a, b| a < 0xD800 && b - 1 >= 0xD800 ? [[a, 0xD7FF], [0xE000, idx[b - 1]]] : [[idx[a], idx[b - 1]]] }.map { |a, b| "#{a}-#{b} " }.join
end

names = %w[L Letter Lu Uppercase_Letter Ll Lt Lm Lo M Mark Mn Mc Me N Number Nd Nl No P Punctuation Pc Pd Ps Pe Pi Pf Po
           S Symbol Sm Sc Sk So Z Separator Zs Zl Zp C Other Cc Cf Co Cn LC Alpha Upper Lower Space Alnum Word Punct Graph
           Print Cntrl XDigit Blank Digit Any ASCII]
classes = names.map { |n| "\\p{#{n}}" } + %w[\P{L} \p{^Lu}] +
          %w[alpha alnum ascii blank cntrl digit graph lower print punct space upper xdigit word].flat_map { |n| ["[[:#{n}:]]", "[[:^#{n}:]]"] } +
          %w[\d \w \s \h \D \W \S \H [a-z\d_] [^\p{L}\s]]
want = classes.map { |c| ruby_ranges(Regexp.new(c)) }
got = pure("(def rxc.classes () bytes #{lit(classes.map { |c| c + "\x01\x02" }.join)})\n", 'rxt.classes').lines.map(&:chomp)
bad = classes.each_index.reject { |i| want[i].strip == got[i].to_s.strip }
bad.each do |i|
  a = want[i].split; b = got[i].to_s.split; k = (0...[a.size, b.size].max).find { |j| a[j] != b[j] }
  puts "class #{classes[i]}: first difference ruby #{a[k, 3].inspect}, pure #{b[k, 3].inspect}"
end
puts "classes: #{classes.size} checked on every code point, #{bad.size} differ"

word = []
prev = false
(0..0x10FFFF).each do |c|
  if c.between?(0xD800, 0xDFFF)
    (word << c; prev = false) if prev
    next
  end
  w = !(("a" + [c].pack('U')) =~ /\Aa\b/)
  word << c if w != prev; prev = w
end
word << 0x110000 if prev
wr = word.each_slice(2).map { |a, b| "#{a}-#{b - 1} " }.join
wg = pure('', 'rxt.word')
a = wr.split; b = wg.split; k = (0...[a.size, b.size].max).find { |j| a[j] != b[j] }
puts "\\b word characters: #{k ? "first difference ruby #{a[k, 3].inspect}, pure #{b[k, 3].inspect}" : 'same'}"

ATOMS = %w[a b c . \w \d \s [ab] [^a] [a-c] \b \B ^ $ \A \z \Z é \p{L} [[:alpha:]] x]
def gen(d, groups)
  return ATOMS.sample if d > 3 || rand < 0.3
  case rand(12)
  when 0, 1 then gen(d + 1, groups) + gen(d + 1, groups)
  when 2 then gen(d + 1, groups) + '|' + gen(d + 1, groups)
  when 3 then groups[0] += 1; '(' + gen(d + 1, groups) + ')'
  when 4 then '(?:' + gen(d + 1, groups) + ')' + %w[* + ? *? +? ?? *+ ++ {2} {1,2} {,2} {1,}?].sample
  when 5 then ['(?=', '(?!', '(?>'].sample + gen(d + 1, groups) + ')'
  when 6 then ['(?<=', '(?<!'].sample + %w[a b ab \w . [ab]c].sample + ')'
  when 7 then groups[0] > 0 ? "\\#{rand(1..groups[0])}" : 'a'
  when 8 then '(?i:' + gen(d + 1, groups) + ')'
  when 9 then groups[0] += 1; '(' + gen(d + 1, groups) + ')' + %w[* + ? *? {0,2}].sample
  else ATOMS.sample + %w[* + ? *? +? {2} {1,3}].sample
  end
end
cases = []
while cases.size < CASES
  src = gen(0, [0])
  flags = [0, 0, 0, 1, 2].sample
  re = begin; Regexp.new(src, (flags & 1 != 0 ? Regexp::IGNORECASE : 0) | (flags & 2 != 0 ? Regexp::MULTILINE : 0)); rescue RegexpError; next; end
  text = Array.new(rand(0..9)) { ['a', 'b', 'c', 'A', 'B', ' ', "\n", 'é', 'x', 'ab'].sample }.join
  cases << [src, flags, re, text]
end
Regexp.timeout = 1.0
$VERBOSE = nil
expect = cases.map do |_, _, re, t|
  m = re.match(t)
  slots = m ? (0...m.size).flat_map { |i| m.byteoffset(i).map { |x| x || -1 } } : []
  "#{slots.join(',')}|#{t.scan(re).size}"
rescue Regexp::TimeoutError
  'timeout'
end
data = cases.map { |src, f, _, t| "#{src}\x01#{f}\x01#{t}\x02" }.join
got = pure("(def rxc.data () bytes #{lit(data)})\n", 'rxt.run').lines.map(&:chomp)
diff = cases.each_index.select { |i| expect[i] != 'timeout' && expect[i] != got[i] }
diff.first(25).each { |i| puts "#{cases[i][0].inspect} flags #{cases[i][1]} on #{cases[i][3].inspect}: ruby #{expect[i]}, pure #{got[i]}" }
puts "random patterns: #{cases.size} cases, #{diff.size} differ, #{expect.count('timeout')} timed out in Ruby"
exit(bad.empty? && wr.strip == wg.strip && diff.empty? ? 0 : 1)
