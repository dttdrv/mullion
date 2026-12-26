#!/bin/sh
# installs Mullion from a release archive: install.sh <wine> [prefix ...], or install.sh --crossover <bottle> [app]
# <wine> is the directory that holds bin/wine, an x86_64 or arm64 Wine. the libraries go where Wine keeps its own, in
# place of its Direct3D, and into each prefix named: a prefix made before them does not know the ones Wine did not have.
# a CrossOver bottle gets a root of its own instead, which its CX_ROOT names: links to the files of CrossOver.app (or
# app), with Mullion as the DXMT the bottle chooses. CrossOver.app stays as it is, so its updates keep this; to undo,
# put back the bottle's cxbottle.conf.before-mullion, and run this again after an update that adds files
set -e
here=$(cd "$(dirname "$0")" && pwd)
owned() { [ "$(stat -f %u "$1")" = "$(id -u)" ]; }
# A bridge has two halves. Validate the release before touching a prefix or replacing any DLLs.
# The i386 DLL uses its WoW64 host's Unix library.
for arch in x86_64 aarch64; do
  if [ -f "$here/$arch-windows/winemetal.dll" ] && [ ! -s "$here/$arch-unix/winemetal.so" ]; then
    echo "incomplete Mullion release: missing $arch-unix/winemetal.so" >&2; exit 1
  fi
done
if [ "$1" = --crossover ]; then
  if [ -z "$2" ] || [ "$#" -gt 3 ] || { [ "$#" -eq 3 ] && [ -z "$3" ]; }; then
    echo "usage: $0 --crossover <bottle> [CrossOver.app]" >&2; exit 1
  fi
  # Only unset overrides use the defaults. An empty override must never select a home bottle.
  bottles=${MULLION_CX_BOTTLES-${HOME:?}/Library/Application Support/CrossOver/Bottles}
  roots=${MULLION_CX_ROOTS-${HOME:?}/Library/Mullion}
  for dir in "$bottles" "$roots"; do
    case $dir/ in
      *'/../'*|*'/./'*|//*|*[[:cntrl:]]*) echo "invalid CrossOver directory: $dir" >&2; exit 1 ;;
      /*) ;;
      *) echo "CrossOver directories must be absolute: $dir" >&2; exit 1 ;;
    esac
  done
  # a name of a bottle, not a path: "..", "." or a slash would reach outside the bottles and the roots
  case $2 in .|..|*/*) echo "\"$2\" is not a bottle name" >&2; exit 1 ;; esac
  conf="$bottles/$2/cxbottle.conf"
  root="${roots%/}/Bottles/$2"
  # CX_ROOT is a quoted config value; awk -v also interprets backslash escapes.
  case $root in *'"'*|*\\*|*[[:cntrl:]]*) echo "invalid CX_ROOT: $root" >&2; exit 1 ;; esac
  # a name with a space that was not quoted arrives as its first word: the list of bottles shows which was meant
  [ -f "$conf" ] || { echo "no bottle named \"$2\"; the bottles are:" >&2; ls "$bottles" >&2; exit 1; }
  # the config we rewrite and the backup we keep must be this user's own regular files, not links elsewhere
  if [ -L "$conf" ] || ! owned "$conf"; then
    echo "bottle config must be a regular file owned by this user: $conf" >&2; exit 1
  fi
  if [ -e "$conf.before-mullion" ] &&
     { [ -L "$conf.before-mullion" ] || [ ! -f "$conf.before-mullion" ] || ! owned "$conf.before-mullion"; }; then
    echo "cannot safely keep the bottle's backup at $conf.before-mullion" >&2; exit 1
  fi
  app=$3
  [ -n "$app" ] || for app in /Applications/CrossOver.app "$HOME/Applications/CrossOver.app"; do
    [ ! -d "$app" ] || break
  done
  # ln stores its target verbatim, so anchor relative app paths at the caller's directory.
  case $app in /*) ;; *) app="$PWD/$app" ;; esac
  cx="$app/Contents/SharedSupport/CrossOver"
  [ -d "$cx/lib/dxmt" ] ||
    { echo "no CrossOver with DXMT${3:+ at $3}: name CrossOver.app after the bottle" >&2; exit 1; }
  if [ "$roots/Bottles" -ef "$bottles" ] || [ -L "$root" ] || [ -e "$root/cxbottle.conf" ]; then
    echo "unsafe CrossOver overlay destination: $root" >&2; exit 1
  fi
  # built in a folder of this run's own and swapped in whole: a step that fails leaves the root as it was
  mkdir -p "$roots/Staging" "$roots/Bottles"
  work=$(mktemp -d "$roots/Staging/XXXXXX")
  new="$work/root"
  pending=
  swapping=
  rollback() {
    # Once published, move this run's root back before restoring the previous one.
    if [ ! -e "$new" ]; then mv "$root" "$new" || return 1; fi
    if [ -e "$work/old" ] || [ -L "$work/old" ]; then
      [ ! -e "$root" ] && [ ! -L "$root" ] && mv "$work/old" "$root"
    fi
  }
  cleanup() {
    if [ -n "$swapping" ] && ! rollback; then
      echo "Could not restore $root; retained staging directory: $work" >&2
    else
      rm -rf "$work"
    fi
    [ -z "$pending" ] || rm -f "$pending"
  }
  trap 'cleanup' EXIT
  mkdir -p "$new/lib/dxmt"
  # A name or a DXMT directory alone cannot identify the owner, even on legacy installs.
  marker=.mullion-bottle-v1
  (cd -P "$bottles/$2" && pwd -P) > "$new/$marker"
  check_owner() {
    if [ -L "$1" ] || ! owned "$1" || [ -e "$1/cxbottle.conf" ] || [ ! -d "$1/lib/dxmt" ] ||
       [ ! -f "$1/$marker" ] || [ -L "$1/$marker" ] || ! cmp -s "$new/$marker" "$1/$marker"; then
      echo "Cannot verify ownership of $root; choose another MULLION_CX_ROOTS or move the old overlay aside" >&2
      exit 1
    fi
  }
  [ ! -e "$root" ] || check_owner "$root"
  for entry in "$cx"/* "$cx"/lib/*; do
    case ${entry#"$cx"/} in lib | lib/dxmt) ;; *) ln -s "$entry" "$new/${entry#"$cx"/}" ;; esac
  done
  cp -R "$here"/*-windows "$here"/*-unix "$new/lib/dxmt/"
  [ -f "$conf.before-mullion" ] || cp "$conf" "$conf.before-mullion"
  # the bottle's environment chooses DXMT and names the root, in place of what it said of either
  pending=$(mktemp "$conf.mullion.XXXXXX")
  # mktemp makes the file private (0600); the bottle's config keeps the mode it had
  chmod "$(stat -f %Lp "$conf")" "$pending"
  awk -v root="$root" '
    function ours() { print "\"CX_GRAPHICS_BACKEND\" = \"dxmt\""; print "\"CX_ROOT\" = \"" root "\""; set = 1 }
    /^"(CX_ROOT|CX_GRAPHICS_BACKEND)"/ { next }
    { print }
    $0 == "[EnvironmentVariables]" { ours() }
    END { if (!set) { print "[EnvironmentVariables]"; ours() } }
  ' "$conf" > "$pending"
  # The config rename commits the swap. Until then cleanup must recover the old root.
  swapping=yes
  if [ -e "$root" ]; then
    mv "$root" "$work/old"
    # Verify the directory actually moved, in case it changed during the copy.
    check_owner "$work/old"
  fi
  mv "$new" "$root"
  mv "$pending" "$conf"
  swapping=
  pending=
  trap - EXIT
  cleanup
  echo "Mullion is installed for the bottle $2; restart it if it runs"
  exit
fi
[ -d "$1/lib/wine" ] || { echo "usage: $0 <wine directory> [wine prefix ...]" >&2; exit 1; }
wine=$1
shift
# ARM64 Wine may also ship x86_64-windows; its x64 programs load the ARM64X DLLs.
native=x86_64
[ ! -d "$wine/lib/wine/aarch64-windows" ] || native=aarch64
if { [ -f "$here/$native-windows/winemetal.dll" ] && [ -d "$wine/lib/wine/$native-windows" ]; } ||
   { [ -f "$here/i386-windows/winemetal.dll" ] && [ -d "$wine/lib/wine/i386-windows" ]; }; then
  if [ ! -d "$wine/lib/wine/$native-unix" ] || [ ! -s "$here/$native-unix/winemetal.so" ]; then
    echo "cannot install the native bridge: need $native-unix/winemetal.so and $wine/lib/wine/$native-unix" >&2
    exit 1
  fi
fi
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
