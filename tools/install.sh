#!/usr/bin/env bash
# Installs a release build on the Steam Frame, for one-off builds that don't
# come through Steam. Run it on the headset, either from the unpacked release
# tarball (it ships next to babble/) or with the tarball itself:
#
#   tar -xf babble-frame-runtime.linuxarm64.<version>.tar.xz && ./install.sh
#   tools/install.sh <tarball> [--dir DIR] [--no-restart]
#
#   --dir         where the driver folder goes
#                 (default: ~/.local/share/babble-frame-runtime/babble)
#   --no-restart  don't restart SteamVR; the new build loads on its next start
#
# Installing again replaces the previous one-off install, which stays next to it
# as babble.previous: the driver goes back to it if the new build cannot run.
# A build that never ran well does not replace an older babble.previous.
# Settings and logs (~/.config/babble-frame-runtime,
# ~/.local/state/babble-frame-runtime) are kept. The folder is registered with SteamVR by the build's own babble-setup,
# which also drops any other Babble driver registration (a Steam install or a
# dev build), so only this one loads. uninstall.sh is copied next to the
# install (~/.local/share/babble-frame-runtime/uninstall.sh) to undo it.
# The install is marked (babble/.install-source) so the runtime offers its own
# updates from GitHub releases; tools/get.sh downloads a release and runs this.
set -euo pipefail

dir="${HOME}/.local/share/babble-frame-runtime/babble"
restart=true
tarball=""
while [[ $# -gt 0 ]]; do
  case "$1" in
    --dir) dir="${2:?--dir needs a value}"; shift 2 ;;
    --no-restart) restart=false; shift ;;
    -h|--help) sed -n '2,23p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    -*) echo "unknown option: $1 (see --help)" >&2; exit 2 ;;
    *) [[ -z "$tarball" ]] || { echo "only one tarball, please" >&2; exit 2; }; tarball="$1"; shift ;;
  esac
done
here="$(cd "$(dirname "$0")" && pwd)"
if [[ -z "$tarball" && ! -e "$here/babble/driver.vrdrivermanifest" ]]; then
  echo "usage: $0 <tarball> [--dir DIR] [--no-restart]" >&2
  exit 2
fi
[[ -z "$tarball" || -f "$tarball" ]] || { echo "no such file: $tarball" >&2; exit 1; }
[[ "$(uname -m)" == aarch64 ]] || { echo "this is an arm64 build for the Steam Frame; run it on the headset" >&2; exit 1; }

dir="${dir%/}"
parent="$(dirname "$dir")"
mkdir -p "$parent"

# Unpack in the parent of the target, so that the swap is a rename on one filesystem.
tmp="$(mktemp -d "${parent}/.babble-install.XXXXXX")"
previous="$dir.previous"
old="$previous"   # Where the build that is in place now goes.
swapping=false
# Put the old build back if the script stops before the new one is in place and registered.
finish() {
  if $swapping && [[ -e "$old" ]]; then
    [[ ! -e "$dir" ]] || mv "$dir" "$tmp/failed"
    mv "$old" "$dir" && echo "the new build was not installed; the old build is back in $dir" >&2
  fi
  rm -rf "$tmp"
}
trap finish EXIT
if [[ -n "$tarball" ]]; then
  echo "unpacking $(basename "$tarball")"
  tar -xf "$tarball" -C "$tmp" babble
else
  echo "copying $here/babble"
  cp -a "$here/babble" "$tmp/babble"
fi
new="$tmp/babble"
for f in driver.vrdrivermanifest bin/linuxarm64/driver_babble.so bin/linuxarm64/babble-runtime \
         bin/linuxarm64/babble-setup; do
  [[ -e "$new/$f" ]] || { echo "not a Babble driver tarball: babble/$f is missing" >&2; exit 1; }
done
# The runtime gets updates from GitHub releases only if this file is in its folder.
echo "install.sh" > "$new/.install-source"

# Swap the folders quickly because the driver shim thinks that a missing folder is an uninstall.
sync -f "$new"
if [[ -e "$dir" ]]; then
  # The driver writes .ran-well after a build ran for a minute, so keep the last build that has it.
  if [[ -e "$previous" && ! -e "$dir/.ran-well" ]]; then
    old="$tmp/old"
  else
    rm -rf "$previous"
  fi
  rm -rf "$dir.failed"
  swapping=true
  mv "$dir" "$old"
  mv "$new" "$dir"
  echo "replaced the install in $dir"
else
  mv "$new" "$dir"
  echo "installed to $dir"
fi

"$dir/bin/linuxarm64/babble-setup" --no-restart
swapping=false

# Keep a copy of the uninstaller with the install, so that you can delete the unpacked tarball.
uninstall="$parent/uninstall.sh"
if [[ -f "$here/uninstall.sh" ]]; then
  cp "$here/uninstall.sh" "$uninstall"
elif [[ -n "$tarball" ]] && tar -xf "$tarball" -C "$tmp" uninstall.sh 2>/dev/null; then
  cp "$tmp/uninstall.sh" "$uninstall"
fi
[[ -f "$uninstall" ]] && chmod +x "$uninstall"

version="$(grep -o 'Babble Frame Runtime V[^"]*' "$dir/resources/settings/settingsschema.vrsettings" 2>/dev/null | head -1 || true)"
[[ -n "$version" ]] && echo "version: ${version#Babble Frame Runtime }"

if systemctl --user --quiet is-active steamvr.service 2>/dev/null; then
  if $restart; then
    echo "restarting SteamVR to load the new build"
    systemctl --user restart steamvr.service
  else
    echo "SteamVR is running the previous build until it restarts"
  fi
fi
if [[ -f "$uninstall" ]]; then
  [[ "$dir" == "${HOME}/.local/share/babble-frame-runtime/babble" ]] && extra="" || extra=" --dir $dir"
  echo "to uninstall: $uninstall$extra"
fi
