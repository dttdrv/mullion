#!/bin/sh
# installs Mullion from a release archive: install.sh <wine> [prefix ...], or install.sh --crossover <bottle> [app]
# <wine> is the directory that holds bin/wine, an x86_64 or arm64 Wine. the libraries go where Wine keeps its own, in
# place of its Direct3D, and into each prefix named: a prefix made before them does not know the ones Wine did not have.
# a CrossOver bottle gets a root of its own instead, which its CX_ROOT names: links to the files of CrossOver.app (or
# app), with Mullion as the DXMT the bottle chooses. CrossOver.app stays as it is, so its updates keep this; to undo,
# put back the bottle's cxbottle.conf.before-mullion, and run this again after an update that adds files
set -e
here=$(cd "$(dirname "$0")" && pwd)
if [ "$1" = --crossover ]; then
  bottles="$HOME/Library/Application Support/CrossOver/Bottles"
  app=$3
  [ -n "$app" ] || for app in /Applications/CrossOver.app "$HOME/Applications/CrossOver.app"; do
    [ ! -d "$app" ] || break
  done
  cx="$app/Contents/SharedSupport/CrossOver"
  [ -n "$2" ] || { echo "usage: $0 --crossover <bottle> [CrossOver.app]" >&2; exit 1; }
  case $2 in
    .|..|*/*|*\\*) echo "invalid bottle name \"$2\"" >&2; exit 1 ;;
  esac
  conf="$bottles/$2/cxbottle.conf"
  # a name with a space that was not quoted arrives as its first word: the list of bottles shows which was meant
  [ -f "$conf" ] || { echo "no bottle named \"$2\"; the bottles are:" >&2; ls "$bottles" >&2; exit 1; }
  [ -d "$cx/lib/dxmt" ] ||
    { echo "no CrossOver with DXMT${3:+ at $3}: name CrossOver.app after the bottle" >&2; exit 1; }
  root="$HOME/Library/Mullion/Bottles/$2"
  tmp="$root.mullion-new.$$"
  old="$root.mullion-old"
  conf_tmp="$conf.mullion.$$"
  cleanup() {
    if [ ! -e "$root" ] && [ -e "$old" ]; then
      mv "$old" "$root" 2>/dev/null || true
    fi
    rm -rf "$tmp" "$conf_tmp"
  }
  trap cleanup 0 1 2 15
  # a previous run killed after moving the overlay has left the original at $old
  if [ ! -e "$root" ] && [ -e "$old" ]; then
    mv "$old" "$root"
  fi
  rm -rf "$tmp" "$old" "$conf_tmp"
  mkdir -p "$tmp/lib/dxmt"
  for entry in "$cx"/* "$cx"/lib/*; do
    case ${entry#"$cx"/} in lib | lib/dxmt) ;; *) ln -s "$entry" "$tmp/${entry#"$cx"/}" ;; esac
  done
  cp -R "$here"/*-windows "$here"/*-unix "$tmp/lib/dxmt/"
  # the bottle's environment chooses DXMT and names the root, in place of what it said of either. the keys are
  # rewritten only inside [EnvironmentVariables], a CRLF or indented section is still that section, and a duplicate
  # section gets the keys once, in the last one
  cp "$conf" "$conf_tmp"
  awk -v root="$root" '
    {
      line[NR] = $0
      sub(/\r$/, "", line[NR])
      stripped = line[NR]
      sub(/^[ \t]+/, "", stripped)
      sub(/[ \t]+$/, "", stripped)
      if (stripped ~ /^\[.*\]$/) {
        env = (stripped == "[EnvironmentVariables]")
        if (env)
          last = NR
        next
      }
      if (env && stripped ~ /^"?(CX_ROOT|CX_GRAPHICS_BACKEND)"?[ \t]*=/)
        skip[NR] = 1
    }
    END {
      if (!last) {
        for (i = 1; i <= NR; i++)
          print line[i]
        print "[EnvironmentVariables]"
        print "\"CX_GRAPHICS_BACKEND\" = \"dxmt\""
        print "\"CX_ROOT\" = \"" root "\""
        exit
      }
      for (i = 1; i <= NR; i++) {
        if (!skip[i])
          print line[i]
        if (i == last) {
          print "\"CX_GRAPHICS_BACKEND\" = \"dxmt\""
          print "\"CX_ROOT\" = \"" root "\""
        }
      }
    }
  ' "$conf" > "$conf_tmp"
  [ -f "$conf.before-mullion" ] || cp "$conf" "$conf.before-mullion"
  if [ -e "$root" ]; then
    mv "$root" "$old"
  fi
  if ! mv "$tmp" "$root"; then
    [ ! -e "$old" ] || mv "$old" "$root"
    exit 1
  fi
  if ! mv "$conf_tmp" "$conf"; then
    rm -rf "$root"
    [ ! -e "$old" ] || mv "$old" "$root"
    exit 1
  fi
  rm -rf "$old"
  trap - 0 1 2 15
  echo "Mullion is installed for the bottle $2; restart it if it runs"
  exit
fi
[ -d "$1/lib/wine" ] || { echo "usage: $0 <wine directory> [wine prefix ...]" >&2; exit 1; }
wine=$1
shift
# the architectures this Wine has: x86_64 for Wine on Rosetta, aarch64 (ARM64X, which its x86_64 programs load as
# ARM64EC) for arm64 Wine
native=
for kind in "$here"/*-windows "$here"/*-unix; do
  [ -d "$wine/lib/wine/$(basename "$kind")" ] || continue
  cp -R "$kind"/. "$wine/lib/wine/$(basename "$kind")/"
  case $(basename "$kind") in
    x86_64-windows) native=${native:-x86_64-windows} ;;
    aarch64-windows) native=aarch64-windows ;;
  esac
done
[ -n "$native" ] || { echo "$wine has neither an x86_64 nor an arm64 Wine in lib/wine" >&2; exit 1; }
# a prefix's system32 has the DLLs of Wine's own architecture, and its syswow64 the 32-bit ones a Wine that runs
# 32-bit programs took above
for prefix; do
  cp "$here/$native"/*.dll "$prefix/drive_c/windows/system32/"
  [ ! -d "$here/i386-windows" ] || [ ! -d "$wine/lib/wine/i386-windows" ] ||
    [ ! -d "$prefix/drive_c/windows/syswow64" ] || cp "$here"/i386-windows/*.dll "$prefix/drive_c/windows/syswow64/"
done
echo "Mullion is installed in $wine"
