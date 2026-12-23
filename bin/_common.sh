# shellcheck shell=bash
SOBER="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SBX_ROOT="$SOBER"
LOGDIR="$SOBER/logs"
STATEDIR="$SOBER/state"
REAL_HOME="${SBX_REAL_HOME:-$HOME}"
export SBX_ROOT SOBER

sbx_ts() { date -Is; }

sbx_log() {
  mkdir -p "$LOGDIR"
  printf '%s %s\n' "$(sbx_ts)" "$*" >> "$LOGDIR/session.log"
}

sbx_init_dirs() {
  mkdir -p "$SOBER/bin" "$SOBER/work" "$SOBER/tmp/run" "$LOGDIR" \
           "$STATEDIR/baseline" \
           "$SOBER/home/.config" "$SOBER/home/.local/share" \
           "$SOBER/home/.local/state" "$SOBER/home/.cache"
  chmod 700 "$SOBER/tmp/run"
  touch "$LOGDIR/session.log" "$LOGDIR/stray.log" "$STATEDIR/installed.pkgs" \
        "$STATEDIR/docker.created.containers" "$STATEDIR/docker.created.volumes" \
        "$STATEDIR/docker.created.networks" "$STATEDIR/docker.created.images"
}

sbx_baseline_ready() {
  [[ -f "$STATEDIR/baseline/pacman.txt" && -f "$STATEDIR/baseline/docker.containers" ]]
}

# noise filter for stray scan (paths that legitimately change on a live desktop)
SBX_NOISE_RE='(/etc/(mtab|ld\.so\.cache|resolv\.conf|passwd|group|shadow|gshadow|-)|/etc/\.pwd\.lock|/var/lib/|/\.cache/(chromium|google-chrome|BraveSoftware|mozilla|discord|Slack|spotify)|/\.config/(chromium|google-chrome|BraveSoftware|mozilla|discord|Slack|spotify|Antigravity|dconf|nwg-shell|hypr|systemd)|/\.local/share/(opencode|opencode-switcher|Trash|AyuGramDesktop|TelegramDesktop|wireplumber|recently-used|kactivitymanagerd|baloo)|/\.local/state/(opencode|kactivity|baloo)|/proc/|/sys/|/run/)'

sbx_scan_stray() {
  local since="${1:-$(( $(date +%s) - 5 ))}" tmp hits
  tmp="$SBX_ROOT/tmp/stray.scan.$$"
  {
    find "$REAL_HOME" -maxdepth 1 -name '.*' -type f -newermt "@$since" 2>/dev/null
    find "$REAL_HOME/.config" "$REAL_HOME/.local" "$REAL_HOME/.cache" \
         "$REAL_HOME/.var" "$REAL_HOME/.docker" -maxdepth 3 -type f \
         -newermt "@$since" 2>/dev/null
    find /etc -maxdepth 2 -type f -newermt "@$since" 2>/dev/null
    find /usr/local/bin /usr/bin /usr/lib -maxdepth 1 -type f -newermt "@$since" 2>/dev/null
  } 2>/dev/null | grep -vE "^$SOBER" | grep -vE "$SBX_NOISE_RE" | sort -u | head -80 > "$tmp"
  hits="$(cat "$tmp")"
  rm -f "$tmp"
  if [[ -n "$hits" ]]; then
    {
      printf '\n# %s stray changes after %s\n' "$(sbx_ts)" "$(date -d "@$since" -Is 2>/dev/null || echo "$since")"
      printf '%s\n' "$hits"
    } >> "$LOGDIR/stray.log"
  fi
}
