#!/bin/bash
set -euo pipefail
export LC_ALL=C
export PATH="/usr/bin:/bin:/usr/sbin:/sbin"

SUPPORT_DIR="/Library/Application Support/CrossDesk"
QUEUE_DIR="${SUPPORT_DIR}/update-queue"
STATUS_FILE="${SUPPORT_DIR}/update-status.json"
INSTALLED_APP="/Applications/CrossDesk.app"
INSTALLED_UPDATER="${INSTALLED_APP}/Contents/MacOS/crossdesk_updater"
LOCK_DIR="/var/run/cn.crossdesk.updater.lock"

if [[ "$EUID" -ne 0 ]]; then
    echo "updater-daemon must run as root" >&2
    exit 1
fi

if ! /bin/mkdir "$LOCK_DIR" 2>/dev/null; then
    exit 0
fi

WORK_DIR=""
cleanup() {
    if [[ -n "$WORK_DIR" && -d "$WORK_DIR" ]]; then
        /bin/rm -rf "$WORK_DIR"
    fi
    /bin/rmdir "$LOCK_DIR" 2>/dev/null || true
}
trap cleanup EXIT

json_escape() {
    local s="$1"
    s="${s//\\/\\\\}"
    s="${s//\"/\\\"}"
    s="${s//$'\n'/\\n}"
    s="${s//$'\r'/}"
    printf '%s' "$s"
}

write_status() {
    local status="$1"
    local message="$2"
    local version="${3:-}"
    local ts
    ts="$(/bin/date -u '+%Y-%m-%dT%H:%M:%SZ')"
    local tmp="${STATUS_FILE}.tmp.$$"
    printf '{"status":"%s","version":"%s","message":"%s","timestamp":"%s"}\n' \
        "$(json_escape "$status")" \
        "$(json_escape "$version")" \
        "$(json_escape "$message")" \
        "$ts" > "$tmp"
    /bin/chmod 0644 "$tmp"
    /bin/mv -f "$tmp" "$STATUS_FILE"
}

extract_designated_req() {
    local app="$1"
    /usr/bin/codesign -dr - "$app" 2>&1 | /usr/bin/awk '/^designated => /{print; exit}'
}

relaunch_crossdesk() {
    local console_user console_uid
    console_user="$(/usr/bin/stat -f '%Su' /dev/console 2>/dev/null || true)"
    if [[ -z "$console_user" || "$console_user" == "root" || "$console_user" == "loginwindow" ]]; then
        return 0
    fi
    console_uid="$(/usr/bin/id -u "$console_user" 2>/dev/null || true)"
    if [[ -z "$console_uid" ]]; then
        return 0
    fi

    # Terminate old CrossDesk instances gracefully, then force if needed.
    /usr/bin/pkill -x CrossDesk 2>/dev/null || true
    local waited=0
    while /usr/bin/pgrep -x CrossDesk >/dev/null 2>&1 && [[ "$waited" -lt 25 ]]; do
        /bin/sleep 0.2
        waited=$((waited + 1))
    done
    if /usr/bin/pgrep -x CrossDesk >/dev/null 2>&1; then
        /usr/bin/pkill -9 -x CrossDesk 2>/dev/null || true
        /bin/sleep 0.5
    fi

    /bin/launchctl asuser "$console_uid" /usr/bin/open -a "$INSTALLED_APP" || true
}

handle_builtin_job() {
    local req_file="${QUEUE_DIR}/job.request"
    if [[ ! -f "$req_file" || -L "$req_file" ]]; then
        return 1
    fi

    local job_dir=""
    job_dir="$(/bin/cat "$req_file" 2>/dev/null | /usr/bin/head -n 1 || true)"
    /bin/rm -f "$req_file"

    if [[ -z "$job_dir" || "$job_dir" != /tmp/crossdesk-update-* || ! -d "$job_dir" || -L "$job_dir" ]]; then
        write_status "error" "Rejected invalid updater job directory"
        return 0
    fi
    if [[ ! -x "$INSTALLED_UPDATER" || -L "$INSTALLED_UPDATER" ]]; then
        write_status "error" "Installed crossdesk_updater not found"
        printf '1\n' > "${job_dir}/daemon.exit" 2>/dev/null || true
        return 0
    fi

    export CROSSDESK_UPDATER_DAEMON_ACTIVE=1
    local rc=0
    "$INSTALLED_UPDATER" --install "$job_dir" || rc=$?
    local exit_tmp="${job_dir}/daemon.exit.tmp.$$"
    printf '%d\n' "$rc" > "$exit_tmp" 2>/dev/null && /bin/chmod 0644 "$exit_tmp" 2>/dev/null && /bin/mv -f "$exit_tmp" "${job_dir}/daemon.exit" 2>/dev/null || true
    if [[ "$rc" -eq 0 ]]; then
        write_status "ok" "Built-in updater job completed"
    else
        write_status "error" "Built-in updater job failed (rc=${rc})"
    fi
    return 0
}

handle_pending_pkg() {
    local pending_pkg="${QUEUE_DIR}/pending.pkg"
    if [[ ! -f "$pending_pkg" || -L "$pending_pkg" ]]; then
        return 1
    fi

    WORK_DIR="$(/usr/bin/mktemp -d /tmp/crossdesk-daemon-XXXXXX)"
    /bin/chmod 0700 "$WORK_DIR"
    local staged_pkg="${WORK_DIR}/update.pkg"
    /bin/mv -f "$pending_pkg" "$staged_pkg"

    if [[ ! -d "$INSTALLED_APP" ]]; then
        write_status "error" "Installed CrossDesk.app not found for signature comparison"
        return 0
    fi

    local installed_req
    installed_req="$(extract_designated_req "$INSTALLED_APP")"
    if [[ -z "$installed_req" || "$installed_req" == *"cdhash"* ]]; then
        write_status "error" "Installed CrossDesk.app lacks a certificate-anchored signature; refusing unattended install"
        return 0
    fi

    local expanded_dir="${WORK_DIR}/expanded"
    if ! /usr/sbin/pkgutil --expand-full "$staged_pkg" "$expanded_dir" >/dev/null 2>&1; then
        write_status "error" "Failed to expand pending.pkg"
        return 0
    fi

    local candidate_app
    candidate_app="$(/usr/bin/find "$expanded_dir" -maxdepth 4 -type d -name 'CrossDesk.app' | /usr/bin/head -n 1 || true)"
    if [[ -z "$candidate_app" || ! -d "$candidate_app" ]]; then
        write_status "error" "CrossDesk.app not found inside pending.pkg"
        return 0
    fi

    local bundle_id new_version
    bundle_id="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "${candidate_app}/Contents/Info.plist" 2>/dev/null || true)"
    new_version="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "${candidate_app}/Contents/Info.plist" 2>/dev/null || true)"
    if [[ "$bundle_id" != "cn.crossdesk.app" ]]; then
        write_status "error" "Unexpected bundle identifier: ${bundle_id}" "$new_version"
        return 0
    fi

    if ! /usr/bin/codesign --verify --deep --strict "$candidate_app" >/dev/null 2>&1; then
        write_status "error" "Candidate CrossDesk.app failed codesign verification" "$new_version"
        return 0
    fi

    local candidate_req
    candidate_req="$(extract_designated_req "$candidate_app")"
    if [[ -z "$candidate_req" || "$candidate_req" != "$installed_req" ]]; then
        write_status "error" "Candidate signature requirement does not match installed CrossDesk.app" "$new_version"
        return 0
    fi

    export CROSSDESK_UPDATER_DAEMON_ACTIVE=1
    if ! /usr/sbin/installer -pkg "$staged_pkg" -target / >/dev/null 2>&1; then
        write_status "error" "macOS installer failed to install pending.pkg" "$new_version"
        return 0
    fi

    relaunch_crossdesk
    write_status "ok" "Installed and relaunched CrossDesk" "$new_version"
    return 0
}

if handle_builtin_job; then
    exit 0
fi
if handle_pending_pkg; then
    exit 0
fi
exit 0
