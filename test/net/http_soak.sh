#!/bin/bash
# http_soak.sh — soak a running BootAI board's HTTP server over its real NIC, with parallel clients
#
#   test/net/http_soak.sh HOST [PORT] [SECONDS]      (PORT 8080, SECONDS 600)
#
# Builds build/test/httpload, then, each a pass/fail step:
#   first byte: 1 client, 500 x /health and 300 x /api/log?offset=0 (the whole boot log): p99 first byte
#               under FIRST_MS (default 5 ms)
#   parallel:   8 clients on /health for SECONDS/2, then 8 clients on a mix (/health, /v1/models,
#               /api/log) for SECONDS/2: every request a whole 200
#   stream:     if a model is loaded, a /v1 stream runs while 2 clients hit /health: all 200, and
#               done before the stream ends (skipped with a note when no model is loaded)
#   api:        after all that, POST /api/cmd still answers with output
# Needs a build with DEBUG_REMOTE=1 (the management API without a token) and serve=PORT.
set -u
host=${1:?usage: $0 HOST [PORT] [SECONDS]}
port=${2:-8080}
secs=${3:-600}
FIRST_MS=${FIRST_MS:-5}
cd "$(dirname "$0")/../.."
mkdir -p build/test
cc -std=c11 -Wall -Wextra -Werror -O2 -o build/test/httpload test/net/httpload.c || exit 2
hl=build/test/httpload
ok=1
step() { local name=$1; shift; echo "== $name"; "$@"; local rc=$?; (( rc == 0 )) || { echo "FAIL: $name"; ok=0; }; }

step "first byte /health" $hl "$host" "$port" -c 1 -n 500 -p /health -f "$FIRST_MS"
step "first byte /api/log" $hl "$host" "$port" -c 1 -n 300 -p "/api/log?offset=0" -f "$FIRST_MS"
half=$(( secs / 2 ))
step "parallel /health ${half}s" $hl "$host" "$port" -c 8 -d "$half" -p /health
# the mix: three runs side by side, 8 clients in all
mix() {
    $hl "$host" "$port" -c 4 -d "$half" -p /health >build/test/soak-a.txt 2>&1 & local a=$!
    $hl "$host" "$port" -c 2 -d "$half" -p /v1/models >build/test/soak-b.txt 2>&1 & local b=$!
    $hl "$host" "$port" -c 2 -d "$half" -p "/api/log?offset=0" >build/test/soak-c.txt 2>&1 & local c=$!
    local rc=0
    for p in $a $b $c; do (( p > 0 )) && { wait "$p" || rc=1; }; done
    cat build/test/soak-a.txt build/test/soak-b.txt build/test/soak-c.txt
    return $rc
}
step "parallel mix ${half}s" mix

models=$(curl -s --max-time 10 "http://$host:$port/v1/models")
if [[ $models == *'"id":"bootai-'* ]]; then
    stream() {
        curl -s -N --max-time 300 -H 'Content-Type: application/json' \
            -d '{"messages":[{"role":"user","content":"Count from 1 to 300, one number per line."}],"max_tokens":256,"stream":true}' \
            "http://$host:$port/v1/chat/completions" >build/test/soak-stream.txt 2>&1 &
        local cpid=$!
        for (( w = 0; w < 60; w++ )); do grep -q '"content"' build/test/soak-stream.txt && break; sleep 0.2; done
        $hl "$host" "$port" -c 2 -n 200 -p /health
        local rc=$?
        local running=0
        kill -0 "$cpid" 2>/dev/null && running=1
        (( cpid > 0 )) && wait "$cpid"
        echo "  stream: $(grep -c '"content"' build/test/soak-stream.txt) chunks, still running when the load ended: $running"
        grep -q 'data: \[DONE\]' build/test/soak-stream.txt && (( rc == 0 && running == 1 ))
    }
    step "stream + /health" stream
else
    echo "== stream: skipped, no model loaded ($models)"
fi
# the management API still answers (its output comes back through the log buffer, which a soak must not fill)
api() {
    local m
    m=$(curl -s --max-time 15 -d '{"cmd":"meminfo"}' "http://$host:$port/api/cmd")
    echo "  POST /api/cmd meminfo -> $(echo "$m" | cut -c1-100)"
    [[ $m == *'"ok":true'* && $m != *'"output":""'* ]]
}
step "/api/cmd after the soak" api
(( ok )) && { echo "PASS: http soak ($host:$port)"; exit 0; }
exit 1
