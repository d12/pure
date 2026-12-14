#!/usr/bin/env ruby
# lib/color.pure against the color gem (HSL to RGB, exact) and the WCAG luminance formula as Ruby computes it (within
# 4 ulp: Ruby's ** is the platform's pow; the text colour chosen must be the same), on random inputs.  ruby tests/color.rb [GEM_LIB_DIR]
# GEM_LIB_DIR: the color gem's lib/ (gem install color -v 1.8, or a bundle's gems/color-1.8/lib).
$LOAD_PATH.unshift(ARGV[0]) if ARGV[0]
require "color"; require "tempfile"
prog = <<~PURE
  ; load: lib/bytes.pure lib/text.pure lib/sys.pure lib/color.pure
  (rec ct.in (stdin bytes)) (rec ct.out (out bytes) (code int))
  (def ct.f ((w (arr bytes)) i) float (bytes->f (get w i "") 0.0))
  (def ct.line ((l bytes)) bytes (let w (sys.words l) (let o (get w 0 "")
    (if (bytes.eq o "h") (color.hex (color.hsl (ct.f w 1) (ct.f w 2) (ct.f w 3)))
      (let c (color.parse (get w 1 "")) (bytes.concat (f->bytes (color.luminance c)) (if (== (color.text-on c 1 0 3.0) 1) " light" " dark")))))))
  (def ct.main ((x ct.in)) ct.out (let ls (sys.lines (. ct.in stdin x)) (new ct.out (text.join (arr (len ls) i (ct.line (get ls i ""))) "\\n") 0)))
PURE
def lum(rgb) = rgb.scan(/../).map { |p| c = p.to_i(16) / 255.0; c <= 0.03928 ? c / 12.92 : ((c + 0.055) / 1.055)**2.4 }.then { |r, g, b| (0.2126 * r) + (0.7152 * g) + (0.0722 * b) }
srand(7); cases = []
3000.times do
  h, s, l = [rand, rand, rand].map { |v| [v, (v * 100).round / 100.0, [0.0, 1.0, 0.5, 1e-6].sample].sample }
  cases << ["h #{h} #{s} #{l}", Color::HSL.from_fraction(h, s, l).to_rgb.html]
  hex = "%06x" % rand(2**24); x = lum(hex); cases << ["l ##{hex}", "#{x} #{1.05 / (x + 0.05) >= 3 ? "light" : "dark"}"]
end
f = Tempfile.new(["color", ".pure"]); f.write(prog); f.close
got = IO.popen(["build/pure", "run", f.path, "ct.main"], "r+") { |io| io.write(cases.map(&:first).join("\n")); io.close_write; io.read }.split("\n")
bad = 0
ulps = 0
same = lambda do |i, want, g|
  next want == g unless i.start_with?("l ")
  (wl, wv), (gl, gv) = want.split, g.to_s.split
  d = ([wl.to_f].pack("G").unpack1("Q>") - [gl.to_f].pack("G").unpack1("Q>")).abs; ulps = [ulps, d].max
  wv == gv && d <= 4 # fpow is within 1 ulp of glibc's pow (docs/float.md); Ruby on macOS differs from glibc too
end
cases.zip(got).each { |(i, want), g| next if same.(i, want, g); bad += 1; puts "#{i}: ruby #{want} pure #{g}" if bad <= 5 }
puts "color: #{cases.size} cases, #{bad} differ from Ruby (luminance within #{ulps} ulp, every light/dark choice the same)"
exit(bad.zero? ? 0 : 1)
