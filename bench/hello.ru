# Minimal Rack hello-world, the Ruby baseline for `pure serve` (see bench/http.sh).
run ->(env) { [200, { "content-type" => "text/plain" }, ["Hello, world!\n"]] }
