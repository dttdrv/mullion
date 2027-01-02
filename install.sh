#!/bin/sh
# installs Mullion from a release archive: install.sh <wine> [prefix ...], or install.sh --crossover <bottle> [app]
# <wine> is the directory that holds bin/wine, an arm64 Wine. the libraries go where Wine keeps its own, in
# place of its Direct3D, and into each prefix named: a prefix made before them does not know the ones Wine did not have.
# a CrossOver bottle gets a root of its own instead, which its CX_ROOT names: links to the files of CrossOver.app (or
# app) and Mullion in lib/mullion. CrossOver.app stays as it is, so its updates keep this. to undo,
# put back the bottle's cxbottle.conf.before-mullion, and run this again after an update that adds files
set -e
here=$(cd "$(dirname "$0")" && pwd)
# the release job fingerprints the libraries after signing. source builds keep their selected architectures.
release_sha256=
if [ -n "$release_sha256" ]; then
  if ! files=$(cd "$here" && export LC_ALL=C && shasum -a 256 -- *-windows/* *-unix/*) ||
     ! digest=$(printf '%s\n' "$files" | shasum -a 256) ||
     [ "${digest%% *}" != "$release_sha256" ]; then
    echo "Mullion release libraries are missing or mixed. Unpack the whole archive into an empty folder." >&2
    exit 1
  fi
fi
# the i386 DLLs use the host's Unix bridge. matching only i386 would install them into an incompatible Wine.
check_host() {
  if [ -f "$here/aarch64-unix/winemetal.so" ] &&
     { [ ! -d "$1/lib/wine/aarch64-unix" ] || [ ! -d "$1/lib/wine/aarch64-windows" ]; }; then
    echo "$1 needs ARM64 Wine for this release" >&2
    exit 1
  fi
}
owned() { [ "$(stat -f %u "$1")" = "$(id -u)" ]; }
# A bridge has two halves. Validate the release before touching a prefix or replacing any DLLs.
# The i386 DLL uses its WoW64 host's Unix library.
for arch in x86_64 aarch64; do
  if [ -f "$here/$arch-windows/winemetal.dll" ] && [ ! -s "$here/$arch-unix/winemetal.so" ]; then
    echo "incomplete Mullion release: missing $arch-unix/winemetal.so" >&2; exit 1
  fi
done
# the DLLs a Wine would take need the bridge of its own architecture, the i386 ones too: they call their 64-bit host's
check_bridge() {
  # ARM64 Wine may also ship x86_64-windows; its x64 programs load the ARM64X DLLs.
  native=x86_64
  [ ! -d "$1/lib/wine/aarch64-windows" ] || native=aarch64
  if { [ -f "$here/$native-windows/winemetal.dll" ] && [ -d "$1/lib/wine/$native-windows" ]; } ||
     { [ -f "$here/i386-windows/winemetal.dll" ] && [ -d "$1/lib/wine/i386-windows" ]; }; then
    if [ ! -d "$1/lib/wine/$native-unix" ] || [ ! -s "$here/$native-unix/winemetal.so" ]; then
      echo "cannot install the native bridge: need $native-unix/winemetal.so and $1/lib/wine/$native-unix" >&2
      exit 1
    fi
  fi
}
if [ "$1" = --crossover ]; then
  if [ -z "$2" ] || [ "$#" -gt 3 ] || { [ "$#" -eq 3 ] && [ -z "$3" ]; }; then
    echo "usage: $0 --crossover <bottle> [CrossOver.app]" >&2; exit 1
  fi
  # Only unset overrides use the defaults. An empty override must never select a home bottle.
  bottles=${MULLION_CX_BOTTLES-${HOME:?}/Library/Application Support/CrossOver/Bottles}
  roots=${MULLION_CX_ROOTS-${HOME:?}/Library/Mullion}
  for dir in "$bottles" "$roots"; do
    case $dir/ in
      /|//*|*'/../'*|*'/./'*|*[[:cntrl:]]*) echo "invalid CrossOver directory: $dir" >&2; exit 1 ;;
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
  backup="$conf.before-mullion"
  if [ -L "$backup" ] || { [ -e "$backup" ] && { [ ! -f "$backup" ] || ! owned "$backup"; }; }; then
    echo "cannot safely keep the bottle's backup at $backup" >&2; exit 1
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
  check_host "$cx"
  check_bridge "$cx"
  if /bin/test "$roots/Bottles" -ef "$bottles" || [ -L "$root" ] || [ -e "$root/cxbottle.conf" ]; then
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
  mkdir -p "$new/lib/mullion"
  # CrossOver's dxmt selector prepends this path to Wine's search. keep the link valid across the swap.
  ln -s mullion "$new/lib/dxmt"
  # the same bottle marker covers earlier releases, which copied directly into CrossOver's backend path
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
    case ${entry#"$cx"/} in lib | lib/mullion | lib/dxmt) ;; *) ln -s "$entry" "$new/${entry#"$cx"/}" ;; esac
  done
  cp -R "$here"/*-windows "$here"/*-unix "$new/lib/mullion/"
  [ -f "$backup" ] || cp "$conf" "$backup"
  # replace the bottle's choice of backend and root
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
wine=$(cd "$1" && pwd)
check_host "$wine"
shift
check_bridge "$wine"
i386="$wine/lib/wine/i386-windows"
wow64=
if [ -d "$here/i386-windows" ] && [ -d "$i386" ]; then wow64=1; fi
# a prefix's system32 has the DLLs of the architecture the prefix was made for, not of every Wine under it. read
# ntdll's PE machine as wineboot does, or kernel32's: WINEARCH=win32 has a 32-bit system32 even when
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
  machine=$(pe_machine "$prefix/drive_c/windows/system32/ntdll.dll" ||
            pe_machine "$prefix/drive_c/windows/system32/kernel32.dll") || {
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
# Wine's x86 emulator choice, read without starting Wine on a 64-bit-only prefix
x86_emulator() {
  module=$(awk '
    /^\[/ { x86 = tolower($1) == "[software\\\\microsoft\\\\wow64\\\\x86]" }
    x86 && /^@=".*"$/ { print substr($0,4,length($0)-4); exit }
  ' "$1/system.reg")
  echo "${module:-xtajit.dll}"
}
# Wine's normal update starts syswow64/rundll32.exe, which an ARM prefix made before its x86 emulator
# may not have. run the same Wine section from its i386 directory before installing the graphics DLLs.
prepare_wow64() (
  prefix=$1
  system="$prefix/drive_c/windows/system32"
  wow="$prefix/drive_c/windows/syswow64"
  [ -f "$system/kernel32.dll" ] && [ -f "$prefix/system.reg" ] || exit 0
  [ ! -f "$wow/kernel32.dll" ] || [ ! -f "$wow/ntdll.dll" ] || exit 0

  module=$(x86_emulator "$prefix")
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
# FEX calculates x87's 80-bit numbers in software unless told to use doubles, which halves the frame rate of a 32-bit
# game that relies on them. Wine gives the prefix's environment to every program in it. a value already there stays
prepare_fex() (
  prefix=$1
  [ -f "$prefix/system.reg" ] || exit 0
  [ "$(x86_emulator "$prefix" | tr '[:upper:]' '[:lower:]')" = libwow64fex.dll ] || exit 0
  # Wine refuses a prefix of another user
  if [ "$(id -u)" = 0 ]; then
    echo "run the installer as the owner of $prefix to speed up x87 math in FEX" >&2
    exit 0
  fi
  WINEPREFIX=$(cd "$prefix" && pwd)
  export WINEPREFIX
  key='HKLM\System\CurrentControlSet\Control\Session Manager\Environment'
  if ! "$wine/bin/wine" reg query "$key" /v FEX_X87REDUCEDPRECISION > /dev/null 2>&1; then
    "$wine/bin/wine" reg add "$key" /v FEX_X87REDUCEDPRECISION /d 1 > /dev/null
  fi
)
prepare_prefixes() {
  while [ "$#" -gt 0 ]; do
    if [ "$2" = "$here/aarch64-windows" ]; then
      prepare_wow64 "$1"
      prepare_fex "$1"
    fi
    shift 2
  done
}
# share tests/run.py's lock even through aliases. keep it in this shell, never in Wine.
exec 9< "$wine"
perl -MFcntl=:flock -e 'open my $wine, "<&=9" or die $!; flock $wine, LOCK_EX | LOCK_NB or die "Wine is in use\n"'
if [ -n "$wow64" ]; then prepare_prefixes "$@" 9<&-; fi

# each destination may be on a different volume. keep the replacements beside the files they replace.
work=$(mktemp -d "${TMPDIR:-/tmp}/mullion.XXXXXXXX")
publishing=
count=0
finish_stock() {
  trap '' HUP INT TERM
  for entry in "$work"/*; do
    [ -L "$entry" ] || continue
    batch=$(readlink "$entry")
    dest=${batch%/*}
    failed=
    if [ -n "$publishing" ]; then
      for original in "$batch"/old/* "$batch"/added/*; do
        [ -f "$original" ] || [ -L "$original" ] || continue
        name=${original##*/}
        # a successful rename took the file out of new
        [ ! -e "$batch/new/$name" ] || continue
        case $original in
          "$batch"/old/*) mv -f "$original" "$dest/$name" || failed=yes ;;
          *) rm -f "$dest/$name" || failed=yes ;;
        esac
      done
    fi
    if [ -n "$failed" ]; then
      echo "Could not restore $dest. Previous files kept in $batch/old" >&2
    else
      rm -rf "$batch"
    fi
  done
  rm -rf "$work"
}
trap finish_stock EXIT
trap 'exit 1' HUP INT TERM

stage() {
  dest=$(cd "$1" && pwd -P)
  filter=$2
  shift 2
  batch=
  for file do
    name=${file##*/}
    target="$dest/$name"
    [ "$filter" != existing ] || [ -f "$target" ] || continue
    if [ ! -f "$file" ] || [ ! -s "$file" ]; then
      echo "missing or empty library: $file" >&2
      exit 1
    fi
    if [ -z "$batch" ]; then
      batch=$(mktemp -d "$dest/.mullion.XXXXXXXX")
      count=$((count + 1))
      ln -s "$batch" "$work/$count" || { rmdir "$batch"; exit 1; }
      mkdir "$batch/new" "$batch/old" "$batch/added"
    fi
    cp "$file" "$batch/new/$name"
    if [ -f "$target" ] || [ -L "$target" ]; then
      [ ! -d "$target" ] || { echo "expected a file: $target" >&2; exit 1; }
      cp -pRP "$target" "$batch/old/$name"
    elif [ -e "$target" ]; then
      echo "expected a file: $target" >&2; exit 1
    else
      : > "$batch/added/$name"
    fi
  done
}

copied=
for kind in "$here"/*-windows "$here"/*-unix; do
  arch=${kind##*/}
  [ -d "$wine/lib/wine/$arch" ] || continue
  stage "$wine/lib/wine/$arch" all "$kind"/*
  # some Wines load their bundled Direct3D first. CrossOver's path can already point at Mullion.
  runtime="$wine/lib/mullion/$arch"
  backend="$wine/lib/dxmt/$arch"
  [ ! -d "$runtime" ] || stage "$runtime" existing "$kind"/*
  if [ -d "$backend" ] && ! /bin/test "$backend" -ef "$runtime"; then
    stage "$backend" existing "$kind"/*
  fi
  case $kind in *-windows) copied=1 ;; esac
done
[ -n "$copied" ] || { echo "$wine has none of the architectures of $here in lib/wine" >&2; exit 1; }
while [ "$#" -gt 0 ]; do
  prefix=$1 dlls=$2
  shift 2
  stage "$prefix/drive_c/windows/system32" all "$dlls"/*.dll
  if [ "${dlls##*/}" != i386-windows ] && [ -n "$wow64" ]; then
    mkdir -p "$prefix/drive_c/windows/syswow64"
    stage "$prefix/drive_c/windows/syswow64" all "$here"/i386-windows/*.dll
  fi
done

publishing=yes
for entry in "$work"/*; do
  batch=$(readlink "$entry")
  for file in "$batch"/new/*; do
    [ -f "$file" ] || continue
    mv -f "$file" "${batch%/*}/${file##*/}"
  done
done
publishing=
echo "Mullion is installed in $wine"
