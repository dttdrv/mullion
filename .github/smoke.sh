#!/usr/bin/env bash
# the workflow checkout supplies the build tools. only the two pinned trees supply source.
set -euo pipefail

if [[ $1 == prepare ]]; then
  pattern='^[1-9][0-9]*( [0-9a-f]{40}){3}( [a-zA-Z0-9_]+)*$'
  [[ $GITHUB_REF_TYPE == branch && $REQUEST =~ $pattern ]] ||
    { echo 'enter PR number, head SHA, main SHA, merge tree and optional GPU test names on a branch' >&2; exit 1; }
  read -r pr head base tree _ <<< "$REQUEST"
  gh api "repos/$GITHUB_REPOSITORY/pulls/$pr" |
    jq -e --arg repo "$GITHUB_REPOSITORY" --arg head "$head" '
      .state == "open" and .base.ref == "main" and .base.repo.full_name == $repo
      and .head.repo.full_name == $repo and .head.sha == $head'
  unset GH_TOKEN

  # a PR's merge ref can still name yesterday's main. fetch both live tips together.
  git init -q --bare revisions
  (
    cd revisions
    git fetch -q --no-tags "$GITHUB_SERVER_URL/$GITHUB_REPOSITORY.git" \
      refs/heads/main:refs/heads/smoke-base "refs/pull/$pr/head:refs/heads/smoke-head"
    [[ $(git rev-parse smoke-base) == "$base" && $(git rev-parse smoke-head) == "$head" ]] ||
      { echo 'main or the PR head moved' >&2; exit 1; }
    actual=$(git merge-tree --write-tree "$base" "$head")
    [[ $actual == "$tree" ]] || { echo "unexpected merge tree $actual" >&2; exit 1; }
    # the commit is local to the job. use the head date so the same pair always has the same ID.
    stamp=$(git show -s --format=%cI "$head")
    export GIT_COMMITTER_DATE=$stamp GIT_AUTHOR_DATE=$stamp
    merge=$(git -c user.name=smoke -c user.email=smoke@invalid commit-tree "$tree" -p "$base" -p "$head" \
      -m "PR $pr on $base")
    git branch smoke-integration "$merge"
  )
  printf '%s\n' "$REQUEST" "$GITHUB_SHA $GITHUB_RUN_ID $GITHUB_RUN_ATTEMPT" > request
  exit 0
fi

manifest() {
  shasum -a 256 request source version.h ./*.json src/artifact/*.dll src/artifact/unix/winemetal.so
  if [[ -n $guests ]]; then
    shasum -a 256 meson-info/intro-tests.json
    find tests -type f -print0 | xargs -0 shasum -a 256 | LC_ALL=C sort
  fi
}

if [[ $1 == verify ]]; then
  read -r _ head base tree guests <<< "$3"
  for role in head integration; do
    (
      cd "$2/$role"
      printf '%s\n' "$3" "$4" | cmp - request
      read -r commit actual parents < source
      if [[ $role == head ]]; then
        [[ $commit == "$head" ]] || { echo "wrong head $commit" >&2; exit 1; }
      else
        [[ $actual == "$tree" && $parents == "$base $head" ]] ||
          { echo "wrong integration tree or parents: $actual $parents" >&2; exit 1; }
      fi
      manifest | cmp - SHA256SUMS
    )
  done
  exit 0
fi

[[ $1 == build ]] || exit 2
read -r _ _ _ _ guests < request
for role in head integration; do
  git clone -q --local --no-tags -b "smoke-$role" revisions "$role"
  out="$PWD/smoke/$role"
  dlls="$out/src/artifact"
  mkdir -p "$dlls/unix"
  (
    cd "$role"
    git config core.abbrev 40
    git submodule update --init --depth 1
    meson setup --cross-file build-arm64ec.txt --buildtype release -Db_ndebug=false \
      -Denable_nvapi=true -Denable_nvngx=true -Dnative_llvm_path="$GITHUB_WORKSPACE/toolchains/llvm-darwin-arm64" \
      -Dwine_build_path="$GITHUB_WORKSPACE/toolchains/wine" --prefix "$PWD/install" build
    meson install -C build
    if [[ -n $guests ]]; then
      # meson install builds every default target. enable tests afterwards to build just the requested ones.
      meson setup --reconfigure -Denable_tests=true build
      python3 ../.github/smoke-guests.py "$out" "$guests"
    fi
    git diff --exit-code HEAD
    git show -s --format='%H %T %P' HEAD | tee "$out/source"
    grep -Fx "#define MULLION_VERSION \"$(git rev-parse HEAD)\"" build/version.h
    cp ../request build/version.h build/compile_commands.json build/meson-info/intro-{compilers,buildoptions}.json "$out/"
    cp install/aarch64-windows/*.dll "$dlls/"
    cp install/aarch64-unix/winemetal.so "$dlls/unix/"
  )
  python3 .github/check-arm64x.py "$dlls"/*.dll
  [[ $(lipo -archs "$dlls/unix/winemetal.so") == arm64 ]] || exit 1
  # older PR heads embedded the HUD and its version in both renderers.
  versioned=(d3d11 d3d12core)
  if jq -e 'any(.[]; endswith("/mullion.dll"))' "$role/build/meson-info/intro-installed.json" >/dev/null; then
    versioned=(mullion)
  fi
  (
    cd "$out"
    jq -e '[.host.c, .host.cpp, .build.c, .build.cpp] | all(.id == "clang" and (.version | startswith("23.")))' intro-compilers.json
    jq -e 'any(.[]; .name == "b_ndebug" and .value == "false")' intro-buildoptions.json
    jq -e 'length > 0 and all(.[]; .command | test("(-D|/D) *NDEBUG([^a-zA-Z0-9_]|$)") | not)' compile_commands.json
    for lib in d3d9 d3d10core d3d11 d3d12 d3d12core dxgi nvapi64 nvngx winemetal; do
      test -s "src/artifact/$lib.dll"
    done
    for lib in "${versioned[@]}"; do
      LC_ALL=C grep -aFq "$(cut -d' ' -f1 source)" "src/artifact/$lib.dll"
    done
    manifest > SHA256SUMS
  )
done
