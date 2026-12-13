# Compares the per-file table sets of two tracker outputs. ruby exp4_compare.rb a.json b.json
require "json"
a, b = ARGV.map { |f| JSON.parse(File.read(f))["files"] }
(a.keys & b.keys).each do |f|
  %w[pg_read pg_written].each do |k|
    next if a[f][k] == b[f][k]
    puts "#{f} #{k}: only in #{File.basename(ARGV[0])}: #{(a[f][k] - b[f][k]).inspect}; only in #{File.basename(ARGV[1])}: #{(b[f][k] - a[f][k]).inspect}"
  end
end
puts "compared #{(a.keys & b.keys).size} files"
