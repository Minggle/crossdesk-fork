#!/bin/bash
# Only run the installed binary on the live system volume. Use each user's
# identity to read their settings and update their own LaunchAgent.
[[ "${3:-}" == / ]] || exit 0
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
executable="${2%/}/CrossDesk.app/Contents/MacOS/CrossDesk"
if [[ -x "$executable" ]]; then
    while read -r account uid; do
        [[ "$uid" =~ ^[0-9]+$ && "$uid" -ge 500 && "$account" != nobody ]] || continue
        /usr/bin/sudo -n -H -u "#$uid" -- /bin/sh -c '
            if [ -f "$HOME/.cache/CrossDesk/config.ini" ] ||
               [ -f "$HOME/Library/LaunchAgents/CrossDesk.plist" ]; then
                exec "$1" --autostart-migrate
            fi' sh "$executable" ||
            echo "CrossDesk will retry startup migration on the next launch for $account." >&2
    done < <(/usr/bin/dscl . -list /Users UniqueID)
fi

# Install or refresh the on-demand LaunchDaemon updater helper so future
# upgrades can run silently without interactive password prompts.
if [[ "$EUID" -eq 0 && -f "${SCRIPT_DIR}/updater_daemon.sh" && -f "${SCRIPT_DIR}/cn.crossdesk.updater.plist" ]]; then
    SUPPORT_DIR="/Library/Application Support/CrossDesk"
    QUEUE_DIR="${SUPPORT_DIR}/update-queue"
    DAEMON_SCRIPT="${SUPPORT_DIR}/updater-daemon.sh"
    DAEMON_PLIST="/Library/LaunchDaemons/cn.crossdesk.updater.plist"

    /bin/mkdir -p "$SUPPORT_DIR" "$QUEUE_DIR"
    /usr/sbin/chown root:wheel "$SUPPORT_DIR"
    /bin/chmod 0755 "$SUPPORT_DIR"
    /usr/sbin/chown root:admin "$QUEUE_DIR"
    /bin/chmod 0775 "$QUEUE_DIR"

    /usr/bin/install -o root -g wheel -m 0755 "${SCRIPT_DIR}/updater_daemon.sh" "$DAEMON_SCRIPT"

    plist_changed=1
    if [[ -f "$DAEMON_PLIST" ]] && /usr/bin/cmp -s "${SCRIPT_DIR}/cn.crossdesk.updater.plist" "$DAEMON_PLIST"; then
        plist_changed=0
    fi
    /usr/bin/install -o root -g wheel -m 0644 "${SCRIPT_DIR}/cn.crossdesk.updater.plist" "$DAEMON_PLIST"

    # Never bootout while the daemon itself is running this installer.
    if [[ "${CROSSDESK_UPDATER_DAEMON_ACTIVE:-0}" != "1" ]]; then
        if [[ "$plist_changed" -eq 1 ]] || ! /bin/launchctl print system/cn.crossdesk.updater >/dev/null 2>&1; then
            /bin/launchctl bootout system "$DAEMON_PLIST" >/dev/null 2>&1 || true
            /bin/launchctl bootstrap system "$DAEMON_PLIST" >/dev/null 2>&1 || true
        fi
    fi
fi

# When installed interactively/manually via .pkg (outside updater_daemon.sh),
# restart CrossDesk if an older instance is currently running so the updated
# binary takes effect immediately.
app_bundle="${2%/}/CrossDesk.app"
if [[ "${CROSSDESK_UPDATER_DAEMON_ACTIVE:-0}" != "1" && -d "$app_bundle" ]] &&
   /usr/bin/pgrep -x CrossDesk >/dev/null 2>&1; then
    console_user="$(/usr/bin/stat -f '%Su' /dev/console 2>/dev/null || true)"
    console_uid=""
    if [[ -n "$console_user" && "$console_user" != "root" && "$console_user" != "loginwindow" ]]; then
        console_uid="$(/usr/bin/id -u "$console_user" 2>/dev/null || true)"
    fi

    /usr/bin/pkill -x CrossDesk 2>/dev/null || true
    waited=0
    while /usr/bin/pgrep -x CrossDesk >/dev/null 2>&1 && [[ "$waited" -lt 25 ]]; do
        /bin/sleep 0.2
        waited=$((waited + 1))
    done
    if /usr/bin/pgrep -x CrossDesk >/dev/null 2>&1; then
        /usr/bin/pkill -9 -x CrossDesk 2>/dev/null || true
        /bin/sleep 0.5
    fi

    if [[ -n "$console_uid" ]]; then
        /bin/launchctl asuser "$console_uid" /usr/bin/open -a "$app_bundle" >/dev/null 2>&1 || true
    fi
fi
exit 0
