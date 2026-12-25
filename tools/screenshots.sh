#!/usr/bin/env bash
# Regenerate the user-guide screenshots in docs/user/assets/ and the README ones in assets/screenshots/.
#
# Usage: tools/screenshots.sh [luciole-binary]
#
# Runs the binary inside a headless Umbriel session with a throwaway home, config
# and D-Bus session, so nothing of the user's desktop or settings is touched.
# Shots use Luciole's built-in dark palette. Needs: umbriel, grim, wtype, wlrctl, magick, cwebp.
# ICON_THEME overrides Rose-Pine-Plus-Dark.
# Timing based: raise PAUSE if a shot comes out half drawn.
set -euo pipefail

bin=${1:-build-debug/luciole}
PAUSE=${PAUSE:-2}
# Window corner radius in output pixels.
RADIUS=${RADIUS:-12}

if [[ ${SHOTS_INNER:-} ]]; then
  # Inside the headless compositor: WAYLAND_DISPLAY is its socket.
  # shellcheck disable=SC2329
  # Headless has no other keyboard: wait for the app to bind wtype's, or the first key is lost.
  press() { wtype -s 300 -d 80 "$@"; }
  shot() { # NAME.webp for the user guide, NAME.png for the README; crop to the window's geometry (global layout) on the capture output
    local try geom size x y outx
    for try in 1 2 3 4 5; do
      sleep "$PAUSE"
      geom=$(umbriel windows | grep -o '[0-9]*x[0-9]*+[0-9]*+[0-9]*' | head -1) || true
      [[ ${geom%%x*} -gt 300 ]] 2>/dev/null && break # a window that is still opening reports a tiny size
      [[ $try -lt 5 ]] || { echo "$1: no window found, raise PAUSE" >&2; exit 1; }
    done
    outx=$(umbriel outputs | awk '/^shots/ {f = 1} f && /Position:/ {split($2, a, ","); print a[1]; exit}')
    size=${geom%%+*}
    IFS=+ read -r _ x y <<<"$geom"
    grim -o shots "$SHOTS_TMP/raw.png"
    # Round the corners with transparency; the compositor draws none.
    magick "$SHOTS_TMP/raw.png" -crop "$size+$((x - outx))+$y" +repage -alpha set \
      \( +clone -channel A -evaluate set 0 +channel -fill white \
      -draw "roundrectangle 0,0 $((${size%%x*} - 1)),$((${size##*x} - 1)) $RADIUS,$RADIUS" \) \
      -compose DstIn -composite -strip "$SHOTS_TMP/shot.png"
    if [[ $1 == *.png ]]; then
      cp "$SHOTS_TMP/shot.png" "$SHOTS_ROOT/assets/screenshots/$1"
    else
      cwebp -quiet -lossless -z 9 "$SHOTS_TMP/shot.png" -o "$SHOTS_ROOT/docs/user/assets/$1"
    fi
    echo "wrote $1"
  }
  go() { # folder; open it in the current tab through the location bar
    sleep 1 # a new tab or pane takes keys once it has drawn
    press -M ctrl -k l -m ctrl
    press "$1"
    press -k Return
    sleep 1
  }
  start() { # folder, [browser] settings...; launch a fresh instance with only those settings
    if [[ $app ]]; then
      kill "$app" 2>/dev/null || true
      wait "$app" || true # it must release its D-Bus name, or the new one hands over to it and exits
      sleep 1
    fi
    rm -f "$XDG_CONFIG_HOME/luciole/settings.toml" # saved by the previous instance
    printf '%s\n' '[browser]' "${@:2}" >"$XDG_CONFIG_HOME/luciole/config.toml"
    "$SHOTS_BIN" "$1" &
    app=$!
    for _ in $(seq 50); do
      umbriel windows | grep -q . && break
      sleep 0.2
    done
    sleep "$PAUSE"
    wlrctl pointer move 9999 9999 # out of the way: a resting pointer highlights what is under it
  }

  app= # pid of our own instance: never pkill by name, that hits the user's windows too
  # Always end the compositor, even on failure; the marker tells the outer script.
  # shellcheck disable=SC2154
  trap 'rc=$?; [[ $rc -eq 0 ]] || touch "$SHOTS_TMP/failed"; kill $app 2>/dev/null || true; kill "$PPID"' EXIT
  # The only output, with a fixed size so every shot is the same size.
  umbriel output-create shots "${OUTPUT:-1280x800@60}"
  sleep 1
  pictures=$HOME/Pictures

  grid='view_mode = "grid"' list='view_mode = "list"' no_preview='show_preview = false'

  start "$pictures" "$grid"
  press -k Down -k Down -k Down -k Down
  shot views-grid.webp
  shot index-hero.webp
  press -M ctrl -k 2 -m ctrl
  shot views-list.webp
  press -M ctrl -k 3 -m ctrl
  shot views-columns.webp

  start "$HOME" "$list"
  shot getting-started-window.webp
  shot sidebar-places.webp
  press -M ctrl -k comma -m ctrl
  shot settings.webp

  start "$HOME/Documents" "$list" "$no_preview"
  press -M ctrl -k t -m ctrl
  go "$HOME/Projects"
  press -k F3
  go "$pictures"
  press -M ctrl -k t -m ctrl
  go "$HOME/Music"
  press -k F6
  shot tabs-split-view.webp

  start "$pictures" "$list"
  press -k Down -k Down
  shot preview-side.webp

  # The README shots fill a larger output.
  umbriel output-destroy shots
  umbriel output-create shots 1600x1000@60
  sleep 1
  start_filled() {
    start "$@"
    umbriel msg window-toggle-maximize-to-edges
    sleep 1
  }

  start_filled "$pictures" "$grid" "$no_preview" 'grid_icon_size = 256'
  press -k Down -k Right
  press -k space
  shot quick-look.png

  start_filled "$HOME/Downloads" "$list" 'group_by = "type"' 'sort_by = "modified"' 'sort_descending = true'
  press -k Down
  shot list-grouped.png

  start_filled "$HOME" "$list"
  press -M ctrl -k 3 -m ctrl
  for key in Down Down Right Right End; do
    press -k "$key"
    sleep 1 # each column loads before the next key
  done
  shot columns-text-preview.png

  start_filled "$pictures" "$grid" "$no_preview" 'grid_icon_size = 160'
  press -k F3
  go "$HOME/Downloads"
  press -M ctrl -k 2 -m ctrl
  shot split-view.png

  exit 0
fi

root=$(cd "$(dirname "$0")/.." && pwd)
bin=$(realpath "$bin")
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp"/{home,config/luciole,cache,data,state,run}
chmod 700 "$tmp/run"
home=$tmp/home

# Fixture: public-domain paintings (see tools/screenshots/pictures/README.md), a few folders and files.
mkdir -p "$home"/{Desktop,Documents/Notes,Downloads,Music/{Albums,Concerts,Playlists},Videos,Pictures/Holidays,Projects/{website,notes},Reports}
cp "$root"/tools/screenshots/pictures/*.jpg "$home/Pictures/"
for f in Documents/notes.txt Documents/budget.csv Projects/{ideas.txt,schedule.csv} Music/{credits.txt,setlist.csv}; do echo "$f" >"$home/$f"; done
for f in groceries.md meeting.txt packing.txt; do echo "$f" >"$home/Documents/Notes/$f"; done
cat >"$home/Documents/Notes/reading-list.md" <<EOF
# Reading list

Books queued for the winter, roughly in order.

## Fiction

- The Left Hand of Darkness, Ursula K. Le Guin
- Piranesi, Susanna Clarke
- A Psalm for the Wild-Built, Becky Chambers

## Essays

- The Living Mountain, Nan Shepherd
EOF
download() { # name, size, date; sparse, only the listed size matters
  truncate -s "$2" "$home/Downloads/$1"
  touch -d "$3" "$home/Downloads/$1"
}
download aurora-0.3.tar.gz 249K '2026-12-02 09:08'
download lease-agreement.pdf 6300K '2026-11-28 12:08'
download invoice-november.pdf 168K '2026-11-27 07:08'
download paper-lanterns.mp3 7900K '2026-11-08 14:08'
download paintings.zip 91M '2026-10-30 05:08'
download live-image-x86_64.iso 2100M '2026-10-30 03:08'
download screen-recording.mp4 38M '2026-10-28 21:08'
cp "$root/tools/screenshots/pictures/storm-off-the-coast.jpg" "$home/Downloads/storm.jpg"
cp "$root/tools/screenshots/pictures/river-landscape.jpg" "$home/Downloads/river.jpg"
touch -d '2026-11-30 06:08' "$home/Downloads/storm.jpg"
touch -d '2026-11-23 21:08' "$home/Downloads/river.jpg"
cat >"$tmp/config/user-dirs.dirs" <<EOF
XDG_DESKTOP_DIR="\$HOME/Desktop"
XDG_DOCUMENTS_DIR="\$HOME/Documents"
XDG_DOWNLOAD_DIR="\$HOME/Downloads"
XDG_MUSIC_DIR="\$HOME/Music"
XDG_PICTURES_DIR="\$HOME/Pictures"
XDG_VIDEOS_DIR="\$HOME/Videos"
EOF
mkdir -p "$tmp/config/gtk-3.0"
printf 'file://%s/Projects Projects\nfile://%s/Reports Reports\n' "$home" "$home" >"$tmp/config/gtk-3.0/bookmarks"
# The icon theme comes from the desktop settings (GSettings, here a plain key file); the theme
# itself is found through the real data dir.
real_data=${XDG_DATA_HOME:-$HOME/.local/share}
icons=${ICON_THEME:-Rose-Pine-Plus-Dark}
if [[ -d $real_data/icons/$icons || -d /usr/share/icons/$icons ]]; then
  mkdir -p "$tmp/config/glib-2.0/settings"
  printf "[org/gnome/desktop/interface]\nicon-theme='%s'\ncolor-scheme='prefer-dark'\n" "$icons" >"$tmp/config/glib-2.0/settings/keyfile"
fi

# Bare windows: a compositor border or rounding would show at the corners cut by shot().
printf '[general]\nshow_cheatsheet = false\n[appearance]\nborder_width = 0\ncorner_radius = 0\n[appearance.shadow]\nenabled = false\n' >"$tmp/umbriel.toml"

env -i PATH="$PATH" WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=0 HOME="$home" \
  XDG_CONFIG_HOME="$tmp/config" XDG_CACHE_HOME="$tmp/cache" XDG_DATA_HOME="$tmp/data" \
  XDG_STATE_HOME="$tmp/state" XDG_RUNTIME_DIR="$tmp/run" \
  XDG_DATA_DIRS="$real_data:/usr/local/share:/usr/share" GSETTINGS_BACKEND=keyfile GVFS_DISABLE_FUSE=1 \
  SHOTS_INNER=1 SHOTS_TMP="$tmp" SHOTS_ROOT="$root" SHOTS_BIN="$bin" \
  PAUSE="$PAUSE" RADIUS="$RADIUS" \
  dbus-run-session -- bash -c '
    umbriel -c "'"$tmp"'/umbriel.toml" -s "'"$0"'"
  ' || true # killed by the driver on exit, so its status says nothing
# The compositor's exit status does not carry the driver's, so check the marker.
[[ ! -e $tmp/failed ]]
