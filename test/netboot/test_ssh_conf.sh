#!/bin/sh
# test_ssh_conf.sh — boot-server test: server/ssh-conf.sh (the node's SSH conf), keys served
# from a file:// URL in place of GitHub, in a throwaway ROOT under WORKDIR.
#   1. enable: ssh=1, a 64-hex host seed, ed25519 keys only (RSA dropped), files 0600
#   2. refresh keeps the host seed; new keys show up
#   3. a failed fetch, and a fetch with no ed25519 key, fall back to the pinned list
#   4. no keys and no pinned list: refused, the old conf stays
#   5. disable removes the conf; refresh then writes nothing
#   6. bad MAC / bad user refused
# Usage: test_ssh_conf.sh SERVER_TOOLS_DIR WORKDIR     Exit: 0 pass, 1 fail.
set -u

tools=${1:?usage: test_ssh_conf.sh SERVER_TOOLS_DIR WORKDIR}
mkdir -p "${2:?workdir}"
w=$(cd "$2" && pwd)/test_ssh_conf
rm -rf "$w"; mkdir -p "$w/root/conf"
fail=0
check() { if [ "$1" -eq 0 ]; then echo "ok   $2"; else echo "FAIL $2"; fail=1; fi; }
mac=aa-bb-cc-dd-ee-ff
c="$w/root/conf/$mac"
K1='ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIKf0oR5cJ6p3sLJwz1bqCOVfEGcpkOu0WLhdDZsNmD3W'
K2='ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIBzJ0hG3BbcZpQyWbuoG2GJZ0Ks9Kbfh7cxAFXmO3qvN'
RSA='ssh-rsa AAAAB3NzaC1yc2EAAAADAQABAAABAQDx'
run() { SSH_KEYS_URL="$1" sh "$tools/ssh-conf.sh" "$w/root" "$mac" "$2" ${3:-} >/dev/null 2>&1; }

printf '%s\n%s\n' "$RSA" "$K1" > "$w/keys1"
run "file://$w/keys1" enable someuser; check $? "enable runs"
grep -qx 'ssh=1' "$c.ssh.conf"; check $? "conf has ssh=1"
grep -Eq '^ssh_host_seed=[0-9a-f]{64}$' "$c.ssh.conf"; check $? "conf has a 64-hex host seed"
[ "$(grep -c '^ssh_key=' "$c.ssh.conf")" -eq 1 ] && grep -qx "ssh_key=$K1" "$c.ssh.conf" && ! grep -q ssh-rsa "$c.ssh.conf"
check $? "ed25519 key kept, RSA dropped"
perm=$(ls -l "$c.ssh.conf" "$c.ssh_host_seed" "$c.ssh_keys.pinned" 2>/dev/null | cut -c1-10 | sort | uniq -c | tr -s " ")
[ "$perm" = " 3 -rw-------" ]; check $? "conf, seed and pinned list are 0600"
[ "$(wc -c < "$c.ssh.conf" | tr -d ' ')" -lt 400 ]; check $? "conf fits beside the rest of the 1024-byte slot"
seed=$(grep '^ssh_host_seed=' "$c.ssh.conf")

printf '%s\n%s\n' "$K1" "$K2" > "$w/keys2"
run "file://$w/keys2" refresh
[ -n "$seed" ] && [ "$(grep "^ssh_host_seed=" "$c.ssh.conf")" = "$seed" ]; check $? "refresh keeps the host seed"
[ "$(grep -c '^ssh_key=' "$c.ssh.conf")" -eq 2 ]; check $? "refresh picks up a new key"

run "file://$w/missing" refresh; check $? "failed fetch still succeeds (pinned)"
[ "$(grep -c '^ssh_key=' "$c.ssh.conf")" -eq 1 ] && grep -qx "ssh_key=$K1" "$c.ssh.conf"
check $? "failed fetch falls back to the pinned list"
printf '%s\n' "$RSA" > "$w/rsaonly"
run "file://$w/rsaonly" refresh
grep -qx "ssh_key=$K1" "$c.ssh.conf"; check $? "fetch with no ed25519 key falls back to the pinned list"

rm -f "$c.ssh_keys.pinned"
cp "$c.ssh.conf" "$w/before"
run "file://$w/missing" refresh
[ $? -ne 0 ] && cmp -s "$c.ssh.conf" "$w/before"; check $? "no keys and no pinned list: refused, old conf kept"

run "file://$w/keys1" disable
[ ! -e "$c.ssh.conf" ] && [ -s "$c.ssh_host_seed" ]; check $? "disable removes the conf, keeps the seed"
run "file://$w/keys1" refresh
[ ! -e "$c.ssh.conf" ]; check $? "refresh after disable writes nothing"

SSH_KEYS_URL="file://$w/keys1" sh "$tools/ssh-conf.sh" "$w/root" zz-bad refresh >/dev/null 2>&1
[ $? -eq 2 ]; check $? "bad MAC refused"
run "file://$w/keys1" enable 'bad/user'
[ $? -eq 2 ]; check $? "bad GitHub user refused"

[ $fail -eq 0 ] && echo "all ok"
exit $fail
