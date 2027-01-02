#!/bin/sh
# node.sh — work on a running BootAI node over SSH (ssh plan 4.6): the management calls the
# plaintext /api/* used to make, now keyed and encrypted. HTTP rides a direct-tcpip channel
# (ssh -W), so /health and /v1 need no open port on the way.
#
# Usage:
#   tools/node.sh HOST cmd COMMAND...   run a REPL command (its exit status comes back)
#   tools/node.sh HOST log [OFFSET]     the node's log from OFFSET (default 0)
#   tools/node.sh HOST version          build, time, image hash
#   tools/node.sh HOST health           GET /health inside SSH (the node must be serving)
#   tools/node.sh HOST get PATH         GET PATH inside SSH, e.g. /v1/models
#   tools/node.sh HOST reboot           reboot; returns once the node took the command
# HOST is what ssh reaches (user@address, or a Host from ~/.ssh/config, ProxyJump and all).
# Env: HTTP_PORT (default 8080), NODE_SSH_OPTS (extra ssh options, word-split).
set -eu

[ $# -ge 2 ] || { sed -n '6,14p' "$0" >&2; exit 2; }
host=$1 verb=$2
shift 2
port=${HTTP_PORT:-8080}
# shellcheck disable=SC2086
s() { ssh -o BatchMode=yes ${NODE_SSH_OPTS:-} "$@"; }

http_get() {
    printf 'GET %s HTTP/1.0\r\n\r\n' "$1" | s -W "127.0.0.1:$port" "$host"
}

case $verb in
    cmd)
        [ $# -ge 1 ] || { echo "node.sh: cmd needs a command" >&2; exit 2; }
        s "$host" "$*" </dev/null ;;
    log) s "$host" "log ${1:-0}" </dev/null ;;
    version) s "$host" version </dev/null ;;
    reboot) s "$host" reboot </dev/null ;;
    health)
        out=$(http_get /health) || { echo "node.sh: no answer on port $port (not serving?)" >&2; exit 1; }
        printf '%s\n' "$out" | tr -d '\r' | sed -n '$p'
        case $out in "HTTP/1.0 200"*) exit 0 ;; *) exit 1 ;; esac ;;
    get)
        [ $# -eq 1 ] || { echo "node.sh: get needs a path" >&2; exit 2; }
        http_get "$1" ;;
    *) echo "node.sh: unknown verb $verb" >&2; exit 2 ;;
esac
