#!/bin/sh
# installs Mullion from a release archive: install.sh <wine> [prefix ...], or install.sh --crossover <bottle> [app]
# <wine> is the directory that holds bin/wine, an arm64 Wine. the libraries go where Wine keeps its own, in
# place of its Direct3D, and into each prefix named: a prefix made before them does not know the ones Wine did not have.
# a CrossOver bottle gets a root of its own instead, which its CX_ROOT names: links to the files of CrossOver.app (or
# app), with Mullion as the DXMT the bottle chooses. CrossOver.app stays as it is, so its updates keep this; to undo,
# put back the bottle's cxbottle.conf.before-mullion, and run this again after an update that adds files
set -e
here=$(cd "$(dirname "$0")" && pwd)
# the i386 DLLs use the host's Unix bridge. matching only i386 would install them into an incompatible Wine.
check_host() {
  if [ -f "$here/aarch64-unix/winemetal.so" ] &&
     { [ ! -d "$1/lib/wine/aarch64-unix" ] || [ ! -d "$1/lib/wine/aarch64-windows" ]; }; then
    echo "$1 needs ARM64 Wine for this release" >&2
    exit 1
  fi
}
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
  check_host "$cx"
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
wine=$(cd "$1" && pwd)
check_host "$wine"
i386="$wine/lib/wine/i386-windows"
wow64=
if [ -d "$here/i386-windows" ] && [ -d "$i386" ]; then wow64=1; fi
shift
# a prefix's system32 has the DLLs of the architecture the prefix was made for, not of every Wine under it. read
# kernel32's PE machine instead of guessing from the Wine directory: WINEARCH=win32 has a 32-bit system32 even when
# the Wine install can run 64-bit programs, and a 32-bit-only Wine has no 64-bit libraries at all
pe_machine() {
  dll=$1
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
  machine=$(pe_machine "$prefix/drive_c/windows/system32/kernel32.dll") || {
    # a prefix Wine has not populated has no kernel32: fall back to the Wine install's architecture, with
    # system.reg saying whether the prefix is 32-bit
    if [ -f "$prefix/system.reg" ] && grep -q '^#arch=win32' "$prefix/system.reg"; then
      machine=332
    elif [ -d "$here/aarch64-windows" ] && [ -d "$wine/lib/wine/aarch64-windows" ]; then
      machine=43620 # an arm64 Wine has an x86_64 side too, for x86_64 programs
    elif [ -d "$here/x86_64-windows" ] && [ -d "$wine/lib/wine/x86_64-windows" ]; then
      machine=34404
    elif [ -n "$wow64" ]; then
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
  if [ -n "$wow64" ] && [ "$machine" != 332 ]; then
    wow="$prefix/drive_c/windows/syswow64"
    if [ -L "$wow" ] || { [ -e "$wow" ] && [ ! -d "$wow" ]; }; then
      echo "$wow must be a directory in the prefix" >&2
      exit 1
    fi
    for dll in "$wow"/kernel32.dll "$wow"/ntdll.dll; do
      if [ -e "$dll" ] && [ "$(pe_machine "$dll")" != 332 ]; then
        echo "$dll is not an i386 library" >&2
        exit 1
      fi
    done
  fi
  # replace each argument with a validated pair before writing to Wine or any prefix
  shift
  set -- "$@" "$prefix" "$dlls"
done
# Wine's normal update starts syswow64/rundll32.exe, which an ARM prefix made before its x86 emulator
# may not have. run the same Wine section from its i386 directory before installing the graphics DLLs.
prepare_wow64() (
  prefix=$1
  system="$prefix/drive_c/windows/system32"
  wow="$prefix/drive_c/windows/syswow64"
  [ -f "$system/kernel32.dll" ] && [ -f "$prefix/system.reg" ] || exit 0
  [ ! -f "$wow/kernel32.dll" ] || [ ! -f "$wow/ntdll.dll" ] || exit 0

  # read Wine's x86 emulator choice without starting Wine on a 64-bit-only prefix
  module=$(awk '
    /^\[/ { x86 = tolower($1) == "[software\\\\microsoft\\\\wow64\\\\x86]" }
    x86 && /^@=".*"$/ { print substr($0,4,length($0)-4); exit }
  ' "$prefix/system.reg")
  module=${module:-xtajit.dll}
  case $module in */*|*\\*) exit 0 ;; esac
  [ -f "$system/$module" ] || [ -f "$wine/lib/wine/aarch64-windows/$module" ] || exit 0
  if [ "$(id -u)" = 0 ] || [ -n "${SUDO_USER:-}" ]; then
    echo "run the installer as the owner of $prefix to set up 32-bit Wine" >&2
    exit 1
  fi

  if [ "$(pe_machine "$i386/rundll32.exe")" != 332 ] || [ ! -f "$wine/share/wine/wine.inf" ]; then
    echo "$wine lacks the 32-bit Wine setup files for $prefix" >&2
    exit 1
  fi
  WINEPREFIX=$(cd "$prefix" && pwd)
  export WINEPREFIX
  inf=$("$wine/bin/winepath" -w "$wine/share/wine/wine.inf")
  inf=$(printf '%s' "$inf" | tr -d '\r')
  "$wine/bin/wine" "$i386/rundll32.exe" setupapi,InstallHinfSection Wow64Install 128 "$inf"
  for dll in "$wow"/kernel32.dll "$wow"/ntdll.dll; do
    [ "$(pe_machine "$dll")" = 332 ] || { echo "Wine did not install the 32-bit $dll" >&2; exit 1; }
  done
)
prepare_prefixes() {
  while [ "$#" -gt 0 ]; do
    if [ "$2" = "$here/aarch64-windows" ]; then prepare_wow64 "$1"; fi
    shift 2
  done
}
if [ -n "$wow64" ]; then prepare_prefixes "$@"; fi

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
  if [ "${dlls##*/}" != i386-windows ] && [ -n "$wow64" ]; then
    mkdir -p "$prefix/drive_c/windows/syswow64"
    cp "$here"/i386-windows/*.dll "$prefix/drive_c/windows/syswow64/"
  fi
done
echo "Mullion is installed in $wine"
