#!/usr/bin/env bash
# Run as the desktop user. Only installation and service operations use sudo.
set -euo pipefail
cd -- "$(dirname -- "$0")"
if (( EUID == 0 )); then
    printf '%s\n' '请以桌面用户执行，不要 sudo 整个脚本。' >&2
    exit 1
fi
autostart="${XDG_CONFIG_HOME:-$HOME/.config}/autostart"
tray="$autostart/tuxedo-control-center-tray.desktop"
ours="$autostart/clevo-panel.desktop"
marker='X-Clevoctl-Managed=true'
previous='[Desktop Entry]
Type=Application
Name=TUXEDO Control Center
Hidden=true'
managed_tray() {
    [[ -f "$tray" ]] && { grep -Fxq "$marker" "$tray" || [[ $(<"$tray") == "$previous" ]]; }
}
restore_tcc() {
    sudo systemctl disable --now clevoctl-sleep.service || true
    sudo systemctl disable --now clevoctl.service
    sudo systemctl unmask tccd.service tccd-sleep.service
    sudo systemctl enable tccd.service tccd-sleep.service
    sudo systemctl start tccd.service
    if managed_tray; then
        rm -- "$tray"
    fi
    if [[ -f "$ours" ]] && grep -Fxq "$marker" "$ours"; then
        rm -- "$ours"
    fi
    printf '%s\n' '已恢复 TCC。若本次会话中仍有 Clevo 面板，请从托盘退出。'
    systemctl is-active tccd.service
}
case "${1:-}" in
    restore-tcc)
        restore_tcc
        ;;
    native)
        [[ $(</sys/class/dmi/id/sys_vendor) == 'HASEE Computer' && $(</sys/class/dmi/id/product_name) == CV15S && $(</sys/class/dmi/id/board_name) == CV15S && $(</sys/class/dmi/id/bios_version) == 1.07.17THZX5 && $(</sys/module/tuxedo_io/version) == 0.3.9 ]] || { printf '%s\n' '硬件、驱动或 BIOS 未匹配，停止安装。' >&2; exit 1; }
        if [[ -e /etc/clevoctl-owner ]] && ! grep -Fxq "CLEVO_UID=$UID" /etc/clevoctl-owner; then
            printf '%s\n' '后台已分配给其他用户。' >&2
            exit 1
        fi
        make check
        sudo -v
        make install
        sudo install -Dm755 target/release/clevo-offset /usr/local/libexec/clevo-offset.new
        sudo mv -f /usr/local/libexec/clevo-offset.new /usr/local/libexec/clevo-offset
        sudo install -Dm755 target/release/clevoctl /usr/local/libexec/clevoctl.new
        sudo mv -f /usr/local/libexec/clevoctl.new /usr/local/libexec/clevoctl
        sudo install -m644 systemd/*.service /etc/systemd/system/
        printf 'CLEVO_UID=%s\n' "$UID" | sudo tee /etc/clevoctl-owner >/dev/null
        sudo systemctl daemon-reload
        sudo systemd-analyze verify clevoctl.service clevoctl-sleep.service
        for unit in tccd.service tccd-sleep.service; do
            if [[ $(systemctl is-enabled "$unit" || true) != masked ]]; then
                sudo systemctl disable "$unit"
                sudo systemctl mask "$unit"
            fi
        done
        sudo systemctl enable clevoctl.service clevoctl-sleep.service
        if ! sudo systemctl restart clevoctl.service || ! "$HOME/.local/bin/clevoctl" config show >/dev/null; then
            printf '%s\n' '启动失败，正在回退 TCC。' >&2
            restore_tcc
            exit 1
        fi
        if [[ ! -e "$tray" ]]; then
            mkdir -p -- "$(dirname -- "$tray")"
            printf '%s\n%s\n' "$previous" "$marker" > "$tray"
        fi
        python3 -I check-install.py
        ;;
    *)
        printf '%s\n' '用法：bash backend.sh native | restore-tcc（会切换硬件控制权）' >&2
        exit 2
        ;;
esac
