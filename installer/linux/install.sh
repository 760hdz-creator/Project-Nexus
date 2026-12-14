#!/bin/bash
# Project Nexus installer for the Steam Deck and other Linux PCs (x86_64, glibc 2.38+).
# Installs (or updates) the latest release into ~/ProjectNexus, with a menu entry and a desktop shortcut.
# Everything stays in your home folder: no root, no pacman, no Flatpak, so SteamOS updates do not remove it.
# Run it again to update: your saves (nand/), builds, disc copy and settings are kept.
#
#   bash install.sh             install or update
#   bash install.sh --no-start  do not start the launcher at the end
#
# Dev/testing: PN_DIR=<folder> (install folder), PN_API=<releases/latest URL>, PN_TARBALL=<local .tar.gz>,
# PN_FAKE_GLIBC=<x.y> (pretend glibc version).
set -u

DIR="${PN_DIR:-$HOME/ProjectNexus}"
FORGE_API="https://git.8gramlabs.com/api/v1/repos/8gramlabs/Project-Nexus/releases/latest"
GITHUB_API="https://api.github.com/repos/760hdz-creator/Project-Nexus/releases/latest"
APPS="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
START=1
[ "${1:-}" = "--no-start" ] && START=0

say() { printf '%s\n' "$*"; }
fail() {
    say "" "ERROR: $*"
    if [ -n "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ] && command -v zenity >/dev/null 2>&1; then
        zenity --error --title="Project Nexus" --width=420 --text="$*" 2>/dev/null
    fi
    [ -t 0 ] && { printf 'Press Enter to close. '; read -r _; }
    exit 1
}

say "Project Nexus installer"
say "Folder: $DIR"
say ""

# 1. Checks.
[ "$(uname -m)" = "x86_64" ] || fail "Project Nexus needs a 64-bit x86 PC (x86_64). This one is $(uname -m)."
for t in curl tar python3; do
    command -v "$t" >/dev/null 2>&1 || fail "'$t' is missing. Install it with your system's package manager, then run this again."
done
glibc="${PN_FAKE_GLIBC:-$(getconf GNU_LIBC_VERSION 2>/dev/null | awk '{print $2}')}"
[ -n "$glibc" ] || glibc="$(ldd --version 2>/dev/null | head -n1 | grep -oE '[0-9]+\.[0-9]+$')"
major="${glibc%%.*}"; minor="${glibc#*.}"; minor="${minor%%.*}"
if [ -z "$glibc" ] || [ "$major" -lt 2 ] || { [ "$major" -eq 2 ] && [ "$minor" -lt 38 ]; }; then
    fail "Project Nexus needs glibc 2.38 or newer; this system has ${glibc:-an unknown version}. Update SteamOS (3.6 or newer) or your distro."
fi

# 2. Find the latest release (forge first, GitHub if the forge does not answer).
TMP="$(mktemp -d)" || fail "Could not make a temporary folder."
trap 'rm -rf "$TMP"' EXIT
tarball="${PN_TARBALL:-}"
if [ -z "$tarball" ]; then
    url=""; tag=""
    for api in ${PN_API:-$FORGE_API $GITHUB_API}; do
        tag=""; url=""
        say "Looking for the latest version: $api"
        curl -fsSL --connect-timeout 15 --max-time 60 "$api" -o "$TMP/release.json" 2>/dev/null || continue
        read -r tag url < <(python3 -I - "$TMP/release.json" <<'PY'
import json, re, sys
try:
    r = json.load(open(sys.argv[1], encoding="utf-8"))
except Exception:
    sys.exit()
for a in r.get("assets") or []:
    if re.fullmatch(r"ProjectNexus-Linux-x64-.*\.tar\.gz", a.get("name", "")):
        print(r.get("tag_name", "?"), a.get("browser_download_url", ""))
        break
PY
)
        [ -n "$url" ] && break
    done
    [ -n "$url" ] || fail "Could not find the latest Project Nexus release. Check your internet connection and try again."
    say "Downloading $tag ..."
    tarball="$TMP/ProjectNexus.tar.gz"
    curl -fL --connect-timeout 15 --progress-bar "$url" -o "$tarball" || fail "The download failed. Try again later."
fi
tar tzf "$tarball" >/dev/null 2>&1 || fail "The downloaded file is damaged. Try again."

# 3. Unpack over the folder (the release holds no saves, settings or builds, so those stay).
updating=0
[ -f "$DIR/ProjectNexus.sh" ] && updating=1
mkdir -p "$DIR/logs" || fail "Could not make $DIR."
say "Unpacking into $DIR ..."
tar xzf "$tarball" -C "$DIR" --strip-components=1 || fail "Unpacking failed (is the disk full?)."
chmod +x "$DIR/ProjectNexus.sh" 2>/dev/null
[ -x "$DIR/runtime/build_linux/launcher" ] || fail "The release looks incomplete (no runtime/build_linux/launcher)."

# 4. Menu entry + desktop shortcut.
mkdir -p "$APPS"
entry="[Desktop Entry]
Type=Application
Name=Project Nexus
Comment=Brawl, Project+ and REX, native PC port
Exec=\"$DIR/ProjectNexus.sh\"
Path=$DIR
Icon=$DIR/runtime/res/icon.png
Terminal=false
Categories=Game;
"
printf '%s' "$entry" > "$APPS/project-nexus.desktop"
desk="$(command -v xdg-user-dir >/dev/null 2>&1 && xdg-user-dir DESKTOP 2>/dev/null)"
[ -n "$desk" ] || desk="$HOME/Desktop"
if [ -d "$desk" ] && [ "$desk" != "$HOME" ]; then
    printf '%s' "$entry" > "$desk/Project Nexus.desktop"
    chmod +x "$desk/Project Nexus.desktop"
    command -v gio >/dev/null 2>&1 && gio set "$desk/Project Nexus.desktop" metadata::trusted true 2>/dev/null
fi
command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$APPS" 2>/dev/null

say ""
if [ "$updating" = 1 ]; then
    say "Project Nexus is updated. Your saves and builds are kept; a game built by an older version shows UPDATE GAME."
else
    say "Project Nexus is installed."
    say "Next, in the launcher: SET UP each game (it asks for your disc image), then Settings > Add to Steam"
    say "to play it from Game Mode. Do SET UP here in Desktop Mode: it opens file pickers."
fi
say "To update later, run this installer again."

if [ "$START" = 1 ] && [ -n "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ]; then
    say "Starting Project Nexus ..."
    (cd "$DIR" && setsid ./ProjectNexus.sh >/dev/null 2>&1 &)
    sleep 2
fi
[ -t 0 ] && { printf 'Press Enter to close. '; read -r _; }
exit 0
