#!/bin/sh
# place.sh — on the boot server: keep a new image under builds/<sha>/ and make
# it what one node (by MAC) boots next. If ROOT/conf/<mac>.conf exists (the
# node's api_token=, serve=, ...), it is injected into the node's copy; the
# generic copy in builds/ never holds a secret. ROOT/conf/<mac>.model.conf
# (model=, model_store=: no secrets, so tools may write it) is appended, and
# ROOT/conf/<mac>.ssh.conf (ssh-conf.sh; its keys are refreshed on every placement).
#
# Usage: place.sh ROOT IMAGE.img.gz MAC        (MAC: aa:bb:.. or aa-bb-..)
#        place.sh ROOT IMAGE.img.gz --good     (the default image, no conf)
set -eu

[ $# -eq 3 ] || { echo "usage: place.sh ROOT IMAGE.img.gz MAC|--good" >&2; exit 2; }
root=$1 image=$2 who=$3
here=$(cd "$(dirname "$0")" && pwd)

sha=$(sha256sum "$image" | cut -c1-12)
mkdir -p "$root/http/builds/$sha"
install -m 0644 "$image" "$root/http/builds/$sha/bootai-duet.img.gz"
ls -1dt "$root"/http/builds/*/ | tail -n +21 | while read -r old; do
    [ "$(readlink "$root/http/good")" = "builds/$(basename "$old")" ] || rm -rf "$old"
done   # keep the last 20 builds (and whatever good points at)

if [ "$who" = "--good" ]; then
    ln -sfn "builds/$sha" "$root/http/good.new"
    mv -T "$root/http/good.new" "$root/http/good"
    echo "good -> builds/$sha"
    exit 0
fi

mac=$(echo "$who" | tr 'A-F:' 'a-f-')
echo "$mac" | grep -Eq '^([0-9a-f]{2}-){5}[0-9a-f]{2}$' || { echo "place.sh: bad MAC $who" >&2; exit 2; }
node="$root/http/nodes/$mac"
mkdir -p "$node"
sh "$here/ssh-conf.sh" "$root" "$mac" refresh || echo "place.sh: ssh keys not refreshed; the last ssh.conf stays"
conf="$root/conf/$mac.conf"
mconf="$root/conf/$mac.model.conf"
sconf="$root/conf/$mac.ssh.conf"
if [ -r "$conf" ] || [ -r "$mconf" ] || [ -r "$sconf" ]; then
    all=$(mktemp "$root/conf/.inject.XXXXXX")
    trap 'rm -f "$all"' EXIT
    chmod 0600 "$all"
    for f in "$conf" "$mconf" "$sconf"; do
        [ -r "$f" ] && { cat "$f"; [ -z "$(tail -c 1 "$f")" ] || echo; }
    done > "$all"
    sh "$here/inject-conf.sh" "$root/http/builds/$sha/bootai-duet.img.gz" "$all" "$node/bootai-duet.img.gz"
else
    install -m 0644 "$root/http/builds/$sha/bootai-duet.img.gz" "$node/bootai-duet.img.gz.new"
    mv "$node/bootai-duet.img.gz.new" "$node/bootai-duet.img.gz"
    echo "no $conf: node boots without a token (management API locked)"
fi
echo "$sha" > "$node/build"
echo "node $mac -> builds/$sha"
