#!/usr/bin/env bash
# Builds the plugin and installs it for the current user, where OBS looks for user plugins:
#   ~/.config/obs-studio/plugins/obs-spotify-now-playing/bin/64bit/obs-spotify-now-playing.so
#   ~/.config/obs-studio/plugins/obs-spotify-now-playing/data/locale/en-US.ini
# (Flatpak OBS: ~/.var/app/com.obsproject.Studio/config/obs-studio/plugins instead.)
#
# Needs: sudo pacman -S --needed obs-studio cmake ninja qt6-base simde curl jq
set -euo pipefail
cd "$(dirname "$0")/.."
name=$(jq -r .name buildspec.json 2>/dev/null || echo obs-spotify-now-playing)

# Ninja for a fresh build dir; an existing one keeps the generator it was made with
# (CMake refuses to switch generators in place).
gen=()
[[ -f build_linux/CMakeCache.txt ]] || gen=(-G Ninja)
cmake -S . -B build_linux "${gen[@]}" -DCMAKE_BUILD_TYPE=Release
cmake --build build_linux
stage=$(mktemp -d)
cmake --install build_linux --prefix "$stage"
dest="${OBS_PLUGINS_DIR:-$HOME/.config/obs-studio/plugins}/$name"
so=$(find "$stage" -name "$name.so" | head -1)
install -Dm755 "$so" "$dest/bin/64bit/$name.so"
mkdir -p "$dest/data"
cp -r data/. "$dest/data/"
rm -rf "$stage"
echo "Installed to $dest (restart OBS)"
