#!/bin/sh
# Builds the Rails side of docs/vs-ruby.md at $1 (default /tmp/rails/vsapp): rails new --minimal plus bootsnap, then the files
# in bench/vsruby/rails (one model, one controller, two routes, a 10,000-row seed, one test file), on SQLite.
# Needs a Ruby with YJIT and `gem install rails puma sqlite3` on PATH.
set -e
D=${1:-/tmp/rails/vsapp}; S=$(cd "$(dirname "$0")" && pwd)/rails
[ -d "$D" ] || rails new "$D" --minimal --skip-git -q
cp -r "$S"/. "$D"/; cd "$D"
# bootsnap, as a default (non --minimal) Rails app has: it takes boot from 1.3 to 0.9 s here
grep -q bootsnap Gemfile || { echo 'gem "bootsnap", require: false' >> Gemfile; echo 'require "bootsnap/setup"' >> config/boot.rb; bundle install --quiet; }
# production over plain HTTP on localhost (no TLS redirect), its database a file like the others
sed -i 's/^  config.force_ssl = true/  config.force_ssl = false/; s/^  config.assume_ssl = true/  config.assume_ssl = false/' config/environments/production.rb
sed -i 's|^  # database: path/to/persistent/storage/production.sqlite3|  database: storage/production.sqlite3|' config/database.yml
for e in development production test; do RAILS_ENV=$e bin/rails db:prepare >/dev/null; done
RAILS_ENV=production bin/rails db:seed; RAILS_ENV=development bin/rails db:seed
