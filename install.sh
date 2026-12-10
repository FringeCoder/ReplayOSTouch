#!/bin/sh
# ReplayOSTouch installer: enables a DSI touchscreen on a Raspberry Pi 5 running ReplayOS
# and mirrors the HDMI picture onto it, without changing anything on the HDMI output.
#
#   curl -fsSL https://raw.githubusercontent.com/FringeCoder/ReplayOSTouch/main/install.sh | sh
#
# Options (pass after "sh -s --" when piping, e.g. "| sh -s -- --port=dsi0 --rotate=270"):
#   --display=td2-7|td2-5|td1   Raspberry Pi Touch Display model (default td2-7)
#                               td2-7: Touch Display 2, 7"   td2-5: Touch Display 2, 5"
#                               td1:   original 7" Touch Display (800x480)
#   --overlay=NAME              use another dtoverlay instead of --display (e.g. a Waveshare panel)
#   --port=dsi1|dsi0            Pi 5 connector the ribbon is in (default dsi1)
#   --rotate=0|90|180|270       rotation of the mirrored picture (default 90)
#   --aspect=4:3|16:9|stretch|source   shape of the mirrored picture (default 4:3)
#   --fps=N                     mirror frame rate (default 60; 30 halves the CPU use)
#   --no-mirror                 only enable the display, do not install the mirror service
#   --version=TAG               install a specific release instead of the latest
#   --reboot                    reboot at the end without asking
#   --uninstall                 remove the mirror service and the display setting
set -eu

REPO="FringeCoder/ReplayOSTouch"
DISPLAY_MODEL="td2-7"
OVERLAY=""
PORT="dsi1"
ROTATE="90"
ASPECT="4:3"
FPS="60"
MIRROR=1
VERSION="latest"
REBOOT=0
UNINSTALL=0

BIN=/usr/local/bin/dsi-mirror
UNIT=/etc/systemd/system/dsi-mirror.service
BEGIN_MARK="# >>> ReplayOSTouch (managed by install.sh, do not edit inside this block)"
END_MARK="# <<< ReplayOSTouch"

say()  { printf '\033[1;36m==>\033[0m %s\n' "$*"; }
warn() { printf '\033[1;33mwarning:\033[0m %s\n' "$*" >&2; }
die()  { printf '\033[1;31merror:\033[0m %s\n' "$*" >&2; exit 1; }

for arg in "$@"; do
    case "$arg" in
        --display=*) DISPLAY_MODEL="${arg#*=}" ;;
        --overlay=*) OVERLAY="${arg#*=}" ;;
        --port=*)    PORT="${arg#*=}" ;;
        --rotate=*)  ROTATE="${arg#*=}" ;;
        --aspect=*)  ASPECT="${arg#*=}" ;;
        --fps=*)     FPS="${arg#*=}" ;;
        --no-mirror) MIRROR=0 ;;
        --version=*) VERSION="${arg#*=}" ;;
        --reboot)    REBOOT=1 ;;
        --uninstall) UNINSTALL=1 ;;
        -h|--help)   sed -n '2,22p' "$0" 2>/dev/null || true; exit 0 ;;
        *) die "unknown option: $arg (see --help)" ;;
    esac
done

[ "$(id -u)" -eq 0 ] || die "run this as root (ReplayOS logs you in as root over SSH)"

# ReplayOS keeps config.user.txt across updates; fall back to config.txt elsewhere.
if grep -q 'include config.user.txt' /boot/firmware/config.txt 2>/dev/null; then
    CONFIG=/boot/firmware/config.user.txt
elif [ -f /boot/firmware/config.txt ]; then
    CONFIG=/boot/firmware/config.txt
else
    die "cannot find /boot/firmware/config.txt - is this ReplayOS on a Raspberry Pi?"
fi

remove_block() {
    [ -f "$CONFIG" ] || return 0
    tmp="$CONFIG.replayostouch.tmp"
    awk -v b="$BEGIN_MARK" -v e="$END_MARK" '
        $0 == b { skip = 1; next }
        $0 == e { skip = 0; next }
        !skip { print }' "$CONFIG" > "$tmp"
    cat "$tmp" > "$CONFIG"; rm -f "$tmp"
}

# ---------------- uninstall ----------------
if [ "$UNINSTALL" -eq 1 ]; then
    say "Removing the mirror service"
    systemctl disable --now dsi-mirror.service 2>/dev/null || true
    rm -f "$UNIT" "$BIN"
    systemctl daemon-reload
    say "Removing the display setting from $CONFIG"
    remove_block
    sed -i 's/^# disabled by ReplayOSTouch: //' "$CONFIG"
    sync
    say "Done. Reboot to switch the touchscreen off: reboot"
    exit 0
fi

# ---------------- checks ----------------
MODEL="$(tr -d '\0' < /proc/device-tree/model 2>/dev/null || echo unknown)"
case "$MODEL" in
    *"Raspberry Pi 5"*|*"Compute Module 5"*) ;;
    *) warn "this was made for the Raspberry Pi 5; detected: $MODEL. The mirror needs the Pi 5's separate DSI device and will not work on a Pi 4." ;;
esac
[ "$(uname -m)" = "aarch64" ] || die "64-bit (aarch64) system required, found $(uname -m)"

if [ -z "$OVERLAY" ]; then
    case "$DISPLAY_MODEL" in
        td2-7) OVERLAY="vc4-kms-dsi-ili9881-7inch" ;;
        td2-5) OVERLAY="vc4-kms-dsi-ili9881-5inch" ;;
        td1)   OVERLAY="vc4-kms-dsi-7inch" ;;
        *) die "unknown --display=$DISPLAY_MODEL (use td2-7, td2-5, td1 or --overlay=NAME)" ;;
    esac
fi
[ -f "/boot/firmware/overlays/$OVERLAY.dtbo" ] || die "overlay $OVERLAY not found in /boot/firmware/overlays"
case "$PORT" in dsi1) OVERLAY_LINE="dtoverlay=$OVERLAY" ;; dsi0) OVERLAY_LINE="dtoverlay=$OVERLAY,dsi0" ;; *) die "--port must be dsi1 or dsi0" ;; esac
case "$ROTATE" in 0|90|180|270) ;; *) die "--rotate must be 0, 90, 180 or 270" ;; esac
case "$FPS" in ''|*[!0-9]*) die "--fps must be a number" ;; esac
case "$ASPECT" in stretch|source) ;; *:*) ;; *) die "--aspect must be like 4:3, or stretch, or source" ;; esac

# ---------------- display overlay ----------------
say "Enabling the touchscreen in $CONFIG ($OVERLAY_LINE)"
[ -f "$CONFIG" ] || : > "$CONFIG"
[ -f "$CONFIG.replayostouch.bak" ] || cp "$CONFIG" "$CONFIG.replayostouch.bak"
BEFORE="$(grep -v '^#' "$CONFIG" | grep -E 'dtoverlay=vc4-kms-dsi-' || true)"
remove_block
# switch off any other DSI panel overlay so two panels do not fight over the port
sed -i 's/^\(dtoverlay=vc4-kms-dsi-.*\)$/# disabled by ReplayOSTouch: \1/' "$CONFIG"
printf '\n%s\n[all]\n%s\n%s\n' "$BEGIN_MARK" "$OVERLAY_LINE" "$END_MARK" >> "$CONFIG"
sync
NEED_REBOOT=1
[ "$BEFORE" = "$OVERLAY_LINE" ] && NEED_REBOOT=0

# ---------------- mirror ----------------
if [ "$MIRROR" -eq 1 ]; then
    if [ "$VERSION" = "latest" ]; then
        BASE="https://github.com/$REPO/releases/latest/download"
    else
        BASE="https://github.com/$REPO/releases/download/$VERSION"
    fi
    TMPD="$(mktemp -d)"
    trap 'rm -rf "$TMPD"' EXIT
    say "Downloading dsi-mirror ($VERSION)"
    curl -fsSL -o "$TMPD/dsi-mirror-aarch64" "$BASE/dsi-mirror-aarch64" || die "download failed: $BASE/dsi-mirror-aarch64"
    curl -fsSL -o "$TMPD/dsi-mirror-aarch64.sha256" "$BASE/dsi-mirror-aarch64.sha256" || die "download failed: checksum file"
    ( cd "$TMPD" && sha256sum -c dsi-mirror-aarch64.sha256 >/dev/null ) || die "checksum mismatch - download corrupted, nothing installed"
    install -m 755 "$TMPD/dsi-mirror-aarch64" "$BIN"

    say "Installing the dsi-mirror service (rotate=$ROTATE aspect=$ASPECT fps=$FPS)"
    cat > "$UNIT" <<EOF
[Unit]
Description=ReplayOSTouch: mirror the HDMI picture to the DSI touchscreen (read-only on HDMI)
After=systemd-udev-settle.service
StartLimitIntervalSec=0

[Service]
ExecStart=$BIN --rotate=$ROTATE --aspect=$ASPECT --fps=$FPS
Restart=always
RestartSec=5
Nice=5

[Install]
WantedBy=multi-user.target
EOF
    systemctl daemon-reload
    systemctl enable dsi-mirror.service >/dev/null 2>&1
    systemctl restart dsi-mirror.service
fi

say "Installed."
if [ "$NEED_REBOOT" -eq 1 ]; then
    if [ "$REBOOT" -eq 1 ]; then
        say "Rebooting to switch the touchscreen on"; sync; reboot
    else
        say "Reboot once to switch the touchscreen on: reboot"
    fi
else
    say "The touchscreen was already enabled; the mirror is running now."
fi
