#!/bin/sh
# ssh-conf.sh — on the boot server: a node's SSH config, injected into its image by place.sh.
#
# BootAI has no TLS, so the boot server fetches the authorized keys (a GitHub user's public
# keys, https://github.com/USER.keys) over HTTPS and hands them to the node with its boot files:
# the same trust as the image itself. Only ssh-ed25519 keys are kept. If the fetch fails or has no
# ed25519 key, the node's pinned list is used (made from the first good fetch; edit it to pin
# other keys). The host key seed is made once per node from /dev/urandom and kept here, so the
# node's host key survives reboots (DUET has no lasting NVRAM). Nothing secret is printed.
#
# Usage: ssh-conf.sh ROOT MAC enable USER    make the seed, fetch the keys, write the conf
#        ssh-conf.sh ROOT MAC refresh        refetch the keys (place.sh runs this)
#        ssh-conf.sh ROOT MAC disable        the kill switch: no SSH from the next boot
# Files (ROOT/conf, 0600): MAC.ssh.user, MAC.ssh_host_seed, MAC.ssh_keys.pinned, MAC.ssh.conf
# SSH_KEYS_URL overrides the URL (tests).
set -eu

[ $# -ge 3 ] || { echo "usage: ssh-conf.sh ROOT MAC enable USER|refresh|disable" >&2; exit 2; }
root=$1 mac=$(echo "$2" | tr 'A-F:' 'a-f-') cmd=$3
echo "$mac" | grep -Eq '^([0-9a-f]{2}-){5}[0-9a-f]{2}$' || { echo "ssh-conf.sh: bad MAC $2" >&2; exit 2; }
c="$root/conf/$mac"
umask 077
mkdir -p "$root/conf"

case "$cmd" in
disable)
    rm -f "$c.ssh.conf" "$c.ssh.user"
    echo "ssh off for $mac from its next boot (seed and pinned keys kept)"
    exit 0 ;;
enable)
    [ $# -eq 4 ] || { echo "usage: ssh-conf.sh ROOT MAC enable USER" >&2; exit 2; }
    echo "$4" | grep -Eq '^[A-Za-z0-9-]{1,39}$' || { echo "ssh-conf.sh: bad GitHub user $4" >&2; exit 2; }
    echo "$4" > "$c.ssh.user"
    if [ ! -s "$c.ssh_host_seed" ]; then
        od -An -tx1 -N32 /dev/urandom | tr -d ' \n' > "$c.ssh_host_seed.new"
        [ "$(wc -c < "$c.ssh_host_seed.new" | tr -d ' ')" -eq 64 ] || { rm -f "$c.ssh_host_seed.new"; echo "ssh-conf.sh: no seed" >&2; exit 1; }
        mv "$c.ssh_host_seed.new" "$c.ssh_host_seed"
        echo "new host key for $mac"
    fi ;;
refresh)
    [ -r "$c.ssh.user" ] || exit 0 ;;   # ssh not enabled for this node
*)
    echo "ssh-conf.sh: unknown command $cmd" >&2; exit 2 ;;
esac

user=$(cat "$c.ssh.user")
url=${SSH_KEYS_URL:-https://github.com/$user.keys}
keys=$(mktemp "$c.keys.XXXXXX")
trap 'rm -f "$keys" "$c.ssh.conf.new"' EXIT
got=0
if curl -fsS --max-time 20 "$url" 2>/dev/null | grep -E '^ssh-ed25519 [A-Za-z0-9+/=]+( .*)?$' | head -n 16 > "$keys"; then
    got=$(grep -c . "$keys" || true)
fi
if [ "$got" -gt 0 ]; then
    [ -s "$c.ssh_keys.pinned" ] || cp "$keys" "$c.ssh_keys.pinned"
    src="$url ($got key(s))"
elif [ -s "$c.ssh_keys.pinned" ]; then
    cp "$c.ssh_keys.pinned" "$keys"
    src="pinned list (fetch failed or had no ed25519 key)"
else
    echo "ssh-conf.sh: no keys from $url and no pinned list; ssh.conf unchanged" >&2
    exit 1
fi

{
    echo "ssh=1"
    echo "ssh_host_seed=$(cat "$c.ssh_host_seed")"
    sed 's/^/ssh_key=/' "$keys"
} > "$c.ssh.conf.new"
mv "$c.ssh.conf.new" "$c.ssh.conf"
echo "ssh conf for $mac: keys from $src"
