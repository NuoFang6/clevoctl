#!/usr/bin/env bash
# Run from the project root as the desktop user. Stock UPower stays installed.
set -euo pipefail
unit=/etc/systemd/system/upower.service.d/60-clevo.conf
binary=/usr/local/libexec/clevo-upowerd
state=/var/lib/upower/cv15s-reserve-v1
[[ $(< /sys/class/power_supply/AC/online) == 1 ]] || { printf '请先接电\n' >&2; exit 1; }
restore() {
    if [[ -f $unit ]] && cmp -s systemd/clevo-upower.conf "$unit"; then
        sudo mv "$unit" "$unit.disabled"
        sudo systemctl daemon-reload
        sudo systemctl restart upower.service
    else
        printf '未找到匹配的 Clevo 覆盖配置，未修改。\n' >&2
        return 1
    fi
}
case ${1:-} in
    restore) restore; exit ;;
    install|update) action=$1 ;;
    *) printf '用法：bash battery/upower.sh install|update|restore\n' >&2; exit 2 ;;
esac
[[ $(< /sys/class/dmi/id/product_name) == CV15S && $(< /sys/class/dmi/id/sys_vendor) == 'HASEE Computer' ]]
[[ $(pkg-config --modversion upower-glib) == 1.91.6 ]]
[[ -x target/release/clevo-upowerd ]]
if [[ $action == update ]]; then
    [[ -x $binary && -f $state ]] && cmp -s systemd/clevo-upower.conf "$unit" || exit 1
    sudo install -m755 "$binary" "$binary.previous"
else
    [[ ! -e $unit ]]
fi
if [[ ! -e $state ]]; then
    seed=$(python3 -I battery/replay-gauge.py target/release/test-gauge --seed "$HOME/.local/state/cv15s-battery/samples.log")
    [[ $seed =~ ^([0-9]+)\ ([0-9]+)$ ]] && ((BASH_REMATCH[1] <= BASH_REMATCH[2] && BASH_REMATCH[2] <= 1000000)) || exit 1
    printf '%s\n' "$seed" | sudo install -m600 /dev/stdin "$state"
fi
rollback() {
    trap - ERR
    if [[ $action == update ]]; then
        sudo install -m755 "$binary.previous" "$binary"
        sudo systemctl restart upower.service
    else
        restore
    fi
    exit 1
}
[[ $(< /sys/class/power_supply/AC/online) == 1 ]]
sudo install -m755 target/release/clevo-upowerd "$binary.new"
sudo mv -f "$binary.new" "$binary"
if [[ $action == install ]]; then
    sudo install -Dm644 systemd/clevo-upower.conf "$unit"
fi
trap rollback ERR
sudo systemctl daemon-reload
sudo systemctl restart upower.service
systemctl is-active --quiet upower.service
for device in battery_BAT0 DisplayDevice; do
    path=/org/freedesktop/UPower/devices/$device
    full=$(busctl --timeout=3s get-property org.freedesktop.UPower "$path" org.freedesktop.UPower.Device EnergyFull)
    [[ $full == 'd 66.6' ]]
    busctl --timeout=3s get-property org.freedesktop.UPower "$path" org.freedesktop.UPower.Device Percentage
done
trap - ERR
