#!/bin/bash
# red.sh — red proof for test_ns_tcp: build it against copies of the stack with one
# fix taken out each, and require the check that covers that fix to FAIL.
#
#   test/host/ns_tcp/red.sh      (make test-ns-tcp-red)
#
# Copies go to build/test/red/; the sources in efi/ are never touched.
set -u
cd "$(dirname "$0")/../../.."
out=build/test/red
mkdir -p "$out"
ok=1

# file | exact line to replace | replacement | check that must FAIL   (fields split on ~)
cases=(
"ns_tcp.c~    if (!slot || pending >= l->backlog) return;~    if (!slot || pending >= 1) return;~backlog: 8 SYNs with no accept pending"
"ns_tcp.c~    if (!slot || pending >= l->backlog) return;~    if (!slot || pending >= l->backlog) { tcp_send_rst(src_ip, dst_port, src_port, 0, seq + 1); return; }~pool: a SYN past the pool is dropped, no RST"
"ns_tcp.c~    if (listeners > 1 && held >= NS_TCP_POOL - TCP_RESERVE) return;~~reserve: with 2 listeners"
"ns_tcp.c~    if (c->rto_at && now >= c->rto_at) tcp_retransmit(c);~~retransmit: resent after the RTO"
"ns_tcp.c~            if (wnd == 0 && off == 0 && c->retries > 0) wnd = 1;~~zerowin: a 1-byte probe"
"ns_tcp.c~        c->state = NS_TCP_ESTABLISHED;   /* now ns_tcp_accept can hand it out */~        { c->state = NS_TCP_ESTABLISHED; return; }~handshake data: data on the handshake ACK is kept"
"ns_tcp.c~            tcp_send_segment(c, TCP_SYN | TCP_ACK, (void *)0, 0);~            ;~synack: a resent SYN gets the SYN+ACK again"
"ns_tcp.c~        if (t->until > now && t->lport == lport && t->rport == rport && tcp_ip_eq(t->ip, ip))~        if (0)~request: the peer's FIN (and its resend) is ACKed from TIME_WAIT"
"ns_tcp_api.c~    if (c->state == NS_TCP_FIN_WAIT_2 && c->app_closed) { tcp_tw_add(c); done = 1; }~~request: slot freed once our FIN is ACKed"
"ns_tcp_internal.h~#define TCP_MAX_RETRIES  7               /* about 16 s of silence, then RST */~#define TCP_MAX_RETRIES  1000~giveup: a peer that never ACKs gets a RST"
)

n=0
for c in "${cases[@]}"; do
    IFS='~' read -r file old new want <<<"$c"
    n=$((n + 1))
    d="$out/$n"
    rm -rf "$d"
    mkdir -p "$d/efi"
    cp efi/ns_tcp.c efi/ns_tcp_api.c efi/ns_tcp_internal.h efi/ns_net.h efi/efi.h "$d/efi/"
    # exact whole-line match, no regex
    OLD=$old NEW=$new awk '$0 == ENVIRON["OLD"] { print ENVIRON["NEW"]; next } { print }' \
        "efi/$file" >"$d/efi/$file"
    if cmp -s "efi/$file" "$d/efi/$file"; then
        echo "FAIL red $n: mutation did not apply to $file ($want)"; ok=0; continue
    fi
    if ! cc -std=c11 -Wall -Wextra -O1 -fshort-wchar -I "$d" -I "$d/efi" -o "$d/test" \
          test/host/ns_tcp/test_ns_tcp.c "$d/efi/ns_tcp.c" "$d/efi/ns_tcp_api.c" 2>"$d/cc.txt"; then
        echo "FAIL red $n: does not build ($want)"; cat "$d/cc.txt"; ok=0; continue
    fi
    "$d/test" >"$d/out.txt" 2>&1
    if grep -qF "FAIL $want" "$d/out.txt"; then
        echo "red  $n: without the fix, FAIL $want"
    else
        echo "FAIL red $n: the test still passes without the fix ($want)"; ok=0
    fi
done
(( ok )) && { echo "PASS: every check fails without its fix"; exit 0; }
exit 1
