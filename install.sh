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
  # a name of a bottle, not a path: "..", "." or a slash would reach outside the bottles and the roots
  case $2 in .|..|*/*) echo "\"$2\" is not a bottle name" >&2; exit 1 ;; esac
  conf="$bottles/$2/cxbottle.conf"
  app=$3
  [ -n "$app" ] || for app in /Applications/CrossOver.app "$HOME/Applications/CrossOver.app"; do
    [ ! -d "$app" ] || break
  done
  cx="$app/Contents/SharedSupport/CrossOver"
  [ -n "$2" ] || { echo "usage: $0 --crossover <bottle> [CrossOver.app]" >&2; exit 1; }
  # a name with a space that was not quoted arrives as its first word: the list of bottles shows which was meant
  [ -f "$conf" ] || { echo "no bottle named \"$2\"; the bottles are:" >&2; ls "$bottles" >&2; exit 1; }
  [ -d "$cx/lib/dxmt" ] ||
    { echo "no CrossOver with DXMT${3:+ at $3}: name CrossOver.app after the bottle" >&2; exit 1; }
  root="$HOME/Library/Mullion/Bottles/$2"
  # built in a folder of this run's own and swapped in whole: a step that fails leaves the root as it was
  mkdir -p "$HOME/Library/Mullion/Staging" "$(dirname "$root")"
  work=$(mktemp -d "$HOME/Library/Mullion/Staging/XXXXXX")
  trap 'rm -rf "$work"' EXIT
  new="$work/root"
  mkdir -p "$new/lib/dxmt"
  for entry in "$cx"/* "$cx"/lib/*; do
    case ${entry#"$cx"/} in lib | lib/dxmt) ;; *) ln -s "$entry" "$new/${entry#"$cx"/}" ;; esac
  done
  cp -R "$here"/*-windows "$here"/*-unix "$new/lib/dxmt/"
  # the old root moved aside, not removed, so no failure leaves one half gone
  [ ! -e "$root" ] || mv "$root" "$work/old"
  mv "$new" "$root"
  [ -f "$conf.before-mullion" ] || cp "$conf" "$conf.before-mullion"
  # the bottle's environment chooses DXMT and names the root, in place of what it said of either
  awk -v root="$root" '
    function ours() { print "\"CX_GRAPHICS_BACKEND\" = \"dxmt\""; print "\"CX_ROOT\" = \"" root "\""; set = 1 }
    /^"(CX_ROOT|CX_GRAPHICS_BACKEND)"/ { next }
    { print }
    $0 == "[EnvironmentVariables]" { ours() }
    END { if (!set) { print "[EnvironmentVariables]"; ours() } }
  ' "$conf" > "$conf.mullion"
  mv "$conf.mullion" "$conf"
  echo "Mullion is installed for the bottle $2; restart it if it runs"
  exit
fi
[ -d "$1/lib/wine" ] || { echo "usage: $0 <wine directory> [wine prefix ...]" >&2; exit 1; }
wine=$1
shift
# a prefix's system32 has the DLLs of the architecture the prefix was made for, not of every Wine under it. read
# kernel32's PE machine instead of guessing from the Wine directory: WINEARCH=win32 has a 32-bit system32 even when
# the Wine install can run 64-bit programs, and a 32-bit-only Wine has no 64-bit libraries at all
prefix_machine() {
  dll="$1/drive_c/windows/system32/kernel32.dll"
  [ -f "$dll" ] || return 1
  # e_lfanew at 0x3c, then the PE signature and IMAGE_FILE_HEADER.Machine
  read -r a b c d <<EOF
$(od -An -t u1 -j 60 -N 4 "$dll" 2>/dev/null)
EOF
  [ -n "$d" ] || return 1
  offset=$(( a + 256 * b + 65536 * c + 16777216 * d ))
  read -r p e z1 z2 a b <<EOF
$(od -An -t u1 -j "$offset" -N 6 "$dll" 2>/dev/null)
EOF
  [ "$p $e $z1 $z2" = "80 69 0 0" ] && [ -n "$b" ] || return 1
  echo $(( a + 256 * b ))
}
for prefix; do
  [ -d "$prefix/drive_c/windows/system32" ] || { echo "$prefix has no system32" >&2; exit 1; }
  machine=$(prefix_machine "$prefix") || {
    # a prefix Wine has not populated has no kernel32: fall back to the Wine install's architecture, with
    # system.reg saying whether the prefix is 32-bit
    if [ -f "$prefix/system.reg" ] && grep -q '^#arch=win32' "$prefix/system.reg"; then
      machine=332
    elif [ -d "$here/aarch64-windows" ] && [ -d "$wine/lib/wine/aarch64-windows" ]; then
      machine=43620 # an arm64 Wine has an x86_64 side too, for x86_64 programs
    elif [ -d "$here/x86_64-windows" ] && [ -d "$wine/lib/wine/x86_64-windows" ]; then
      machine=34404
    elif [ -d "$here/i386-windows" ] && [ -d "$wine/lib/wine/i386-windows" ]; then
      machine=332
    else
      echo "cannot read the architecture of $prefix" >&2
      exit 1
    fi
  }
  case $machine in
    332) dlls="$here/i386-windows" ;; # IMAGE_FILE_MACHINE_I386
    34404) dlls="$here/x86_64-windows" ;; # IMAGE_FILE_MACHINE_AMD64
    43620|42561|42574) dlls="$here/aarch64-windows" ;; # ARM64, ARM64EC, ARM64X
    *) echo "unknown architecture $machine in $prefix" >&2; exit 1 ;;
  esac
  [ -d "$dlls" ] || { echo "$here has no $(basename "$dlls") for $prefix" >&2; exit 1; }
  [ -d "$wine/lib/wine/${dlls##*/}" ] || { echo "$wine cannot load $dlls for $prefix" >&2; exit 1; }
  # replace each argument with a validated pair before writing to Wine or any prefix
  shift
  set -- "$@" "$prefix" "$dlls"
done
# the architectures this Wine has: x86_64 for Wine on Rosetta, aarch64 (ARM64X, which its x86_64 programs load as
# ARM64EC) for arm64 Wine. a 32-bit-only Wine has i386-windows alone
copied=
for kind in "$here"/*-windows "$here"/*-unix; do
  arch=${kind##*/}
  [ -d "$wine/lib/wine/$arch" ] || continue
  cp -R "$kind"/. "$wine/lib/wine/$arch/"
  # some Wines load their bundled Direct3D before lib/wine. update both sides of that bridge together
  for runtime in "$wine/lib/mullion/$arch" "$wine/lib/dxmt/$arch"; do
    [ -d "$runtime" ] || continue
    for lib in "$kind"/*; do
      [ -f "$runtime/${lib##*/}" ] || continue
      cp "$lib" "$runtime/"
    done
  done
  case $kind in *-windows) copied=1 ;; esac
done
[ -n "$copied" ] || { echo "$wine has none of the architectures of $here in lib/wine" >&2; exit 1; }
while [ "$#" -gt 0 ]; do
  prefix=$1 dlls=$2
  shift 2
  cp "$dlls"/*.dll "$prefix/drive_c/windows/system32/"
  if [ "${dlls##*/}" != i386-windows ] && [ -d "$here/i386-windows" ] &&
     [ -d "$wine/lib/wine/i386-windows" ] &&
     [ -d "$prefix/drive_c/windows/syswow64" ]; then
    cp "$here"/i386-windows/*.dll "$prefix/drive_c/windows/syswow64/"
  fi
done
echo "Mullion is installed in $wine"
