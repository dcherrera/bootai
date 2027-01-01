#!/bin/sh
# install.sh — add BootAI legacy PXE boot to a Linux box that already runs
# dnsmasq as the DHCP server of a private boot link, and serve the boot files
# over HTTP with busybox httpd. Run as root. Nothing else on the box changes:
# one systemd drop-in adds --conf-file to the dnsmasq unit, one new unit serves
# HTTP. "uninstall" removes both and restarts the dnsmasq unit.
#
# Usage:
#   install.sh install   --unit U --server-ip IP --root DIR --port P --user USER [--node MAC,NAME,IP]
#   install.sh uninstall --unit U
#   install.sh status    --unit U --root DIR
#
#   --unit       the systemd unit running the link's dnsmasq (must not use --conf-file yet)
#   --server-ip  the boot server's address on that link (next-server, HTTP bind)
#   --root       boot tree: tftp/{undionly.kpxe,bootai.ipxe}, http/{memdisk,good/,nodes/}
#                (stage.sh fills it)
#   --port       HTTP port on --server-ip
#   --user       user that owns --root and runs the HTTP server
#   --node       optional: pin one node by MAC to a fixed name + address
set -eu

here=$(cd "$(dirname "$0")" && pwd)
etc=/etc/bootai-netboot
conf=$etc/dnsmasq-bootai.conf
http_unit=bootai-http.service

die() { echo "install.sh: $*" >&2; exit 1; }

action=${1:-}; [ $# -gt 0 ] && shift
unit= ip= root= port= user= node=
while [ $# -gt 0 ]; do
    case $1 in
        --unit) unit=$2; shift 2 ;;
        --server-ip) ip=$2; shift 2 ;;
        --root) root=$2; shift 2 ;;
        --port) port=$2; shift 2 ;;
        --user) user=$2; shift 2 ;;
        --node) node=$2; shift 2 ;;
        *) die "unknown argument: $1" ;;
    esac
done
[ -n "$unit" ] || die "--unit is required"
dropin_dir=/etc/systemd/system/$unit.d
dropin=$dropin_dir/bootai-netboot.conf

# The unit's own ExecStart (from its unit file, not from our drop-in).
unit_execstart() {
    systemctl cat "$unit" | awk '
        /^# \/etc\/systemd\/system\/.*\.d\// { indropin = 1 }
        /^# \/(etc|lib|usr)\/.*\.service$/     { indropin = 0 }
        !indropin && /^ExecStart=/ { sub(/^ExecStart=/, ""); print; exit }'
}

do_status() {
    echo "unit:      $unit ($(systemctl is-active "$unit" 2>/dev/null || true))"
    echo "drop-in:   $( [ -f "$dropin" ] && echo "$dropin" || echo none)"
    echo "http:      $(systemctl is-active "$http_unit" 2>/dev/null || echo inactive)"
    if [ -n "$root" ]; then
        for f in tftp/undionly.kpxe tftp/bootai.ipxe http/memdisk http/good/bootai-duet.img.gz; do
            printf '%-32s %s\n' "$f" "$( [ -r "$root/$f" ] && echo ok || echo MISSING)"
        done
    fi
}

do_install() {
    [ "$(id -u)" -eq 0 ] || die "run as root"
    [ -n "$ip" ] && [ -n "$root" ] && [ -n "$port" ] && [ -n "$user" ] || die "install needs --server-ip --root --port --user"
    command -v busybox >/dev/null || die "busybox not installed"
    systemctl cat "$unit" >/dev/null 2>&1 || die "no unit $unit"
    start=$(unit_execstart)
    case $start in
        *dnsmasq*) ;;
        *) die "$unit does not run dnsmasq" ;;
    esac
    case $start in
        *--conf-file*|*" -C "*) die "$unit already passes a config file; add the lines by hand" ;;
    esac
    for f in tftp/undionly.kpxe tftp/bootai.ipxe http/memdisk http/good/bootai-duet.img.gz; do
        [ -r "$root/$f" ] || die "missing $root/$f (run stage.sh first)"
    done
    if ! systemctl is-active -q "$http_unit" && ss -Hlnt "sport = :$port" | grep -q .; then
        die "port $port is already in use"
    fi

    node_line="# (no node pinned)"
    if [ -n "$node" ]; then
        mac=${node%%,*}; rest=${node#*,}; name=${rest%%,*}; nip=${rest#*,}
        node_line="dhcp-host=$mac,$name,$nip,set:bootai"
    fi

    mkdir -p "$etc" "$dropin_dir"
    sed -e "s|@ROOT@|$root|g" -e "s|@SERVER_IP@|$ip|g" -e "s|@NODE_MAC@|${node%%,*}|g" \
        -e "s|@NODE_LINE@|$node_line|" "$here/dnsmasq-bootai.conf.in" > "$conf.new"
    mv "$conf.new" "$conf"

    {
        echo "# Added by BootAI tools/netboot/server/install.sh; remove with 'install.sh uninstall'."
        echo "[Service]"
        echo "ExecStart="
        echo "ExecStart=$start --conf-file=$conf"
    } > "$dropin.new"
    mv "$dropin.new" "$dropin"

    sed -e "s|@ROOT@|$root|g" -e "s|@SERVER_IP@|$ip|g" -e "s|@PORT@|$port|g" \
        -e "s|@USER@|$user|g" -e "s|@DHCP_UNIT@|$unit|g" \
        "$here/bootai-http.service.in" > "/etc/systemd/system/$http_unit"

    dnsmasq --test --conf-file="$conf" >/dev/null 2>&1 || die "dnsmasq rejects $conf (dnsmasq --test --conf-file=$conf)"
    systemctl daemon-reload
    systemctl restart "$unit"
    systemctl enable --now "$http_unit"
    systemctl restart "$http_unit"
    sleep 1
    systemctl is-active -q "$unit" || { journalctl -u "$unit" -n 20 --no-pager; die "$unit failed to start"; }
    systemctl is-active -q "$http_unit" || { journalctl -u "$http_unit" -n 20 --no-pager; die "$http_unit failed"; }
    do_status
    echo "installed"
}

do_uninstall() {
    [ "$(id -u)" -eq 0 ] || die "run as root"
    systemctl disable --now "$http_unit" 2>/dev/null || true
    rm -f "/etc/systemd/system/$http_unit" "$dropin" "$conf"
    rmdir "$dropin_dir" "$etc" 2>/dev/null || true
    systemctl daemon-reload
    systemctl restart "$unit"
    echo "uninstalled"
}

case $action in
    install) do_install ;;
    uninstall) do_uninstall ;;
    status) do_status ;;
    *) die "usage: install.sh install|uninstall|status --unit U ..." ;;
esac
