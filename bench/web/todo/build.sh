#!/bin/sh
# Bundle sizes of the todo app (README, Comparisons): React and Vue with esbuild, production, minified; gzip -9.
# Angular: angular/ is the same app as a standalone component, built with `ng build` (production).
cd "$(dirname "$0")"; [ -d node_modules ] || npm install --silent
D='--define:process.env.NODE_ENV="production" --define:__VUE_OPTIONS_API__=false --define:__VUE_PROD_DEVTOOLS__=false --define:__VUE_PROD_HYDRATION_MISMATCH_DETAILS__=false'
npx esbuild react.jsx --bundle --minify --jsx=automatic $D --outfile=out/react.js --log-level=warning
npx esbuild vue.js --bundle --minify $D --alias:vue=vue/dist/vue.runtime.esm-bundler.js --outfile=out/vue.js --log-level=warning
for f in out/react.js out/vue.js; do echo "$f $(wc -c <$f) B, gzip $(gzip -9c $f | wc -c) B"; done
(cd angular && { [ -d node_modules ] || npm install --silent; } && npx ng build >/dev/null)
if [ -d angular/dist ]; then t=0; g=0; for f in angular/dist/*/browser/*.js; do t=$((t+$(wc -c <$f))); g=$((g+$(gzip -9c $f | wc -c))); done; echo "angular $t B, gzip $g B"; fi
