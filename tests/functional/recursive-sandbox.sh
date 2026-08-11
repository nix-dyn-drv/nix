#!/usr/bin/env bash

# recursive-nix INSIDE the sandbox.
#
# `recursive.sh` cannot cover this --- it carries a TODO saying a sandbox feature can't
# easily be enabled there --- so `ChrootLinuxDerivationBuilder::addDependencyImpl` has no
# test at all, and neither does the mount-namespace capture it depends on. Verified by
# mutation: making that function throw when reached leaves recursive.sh green.
#
# The trick is which paths the sandbox is given. Binding all of /nix/store would make the
# realised path visible whether or not addDependency did anything, so the test would pass
# vacuously. Instead only the *system* nix's closure is bound --- real store paths, enough
# for the builder to talk to the recursive daemon --- and the path being realised is
# created after that, so nothing but addDependency can make it appear.

source common.sh

requireSandboxSupport
requiresUnprivilegedUserNamespaces
needLocalStore "the sandbox only runs on the builder side"

TODO_NixOS

enableFeatures 'recursive-nix'
restartDaemon

# A store path that is not an input to the derivation.
echo made-outside >"$TEST_ROOT"/outsider-file
outsider=$(nix store add-path "$TEST_ROOT"/outsider-file --name outsider)
export outsider

# The builder needs a working `nix`, and under a chroot it has to be bind-mounted in.
# Use the system one, which lives in the store and has a closure we can enumerate; the
# binary under test is the daemon-side builder, not the one the builder script calls.
# `command -v nix` here is the binary under test, which lives in the build tree and has
# no closure to enumerate. Look for one that is genuinely in the store instead.
sysNix=""
for candidate in /run/current-system/sw/bin/nix "$(command -v nix)"; do
  resolved=$(readlink -f "$candidate" 2>/dev/null) || continue
  if [[ $resolved =~ ^/nix/store/ ]]; then
    sysNix=$resolved
    break
  fi
done
if [[ -z $sysNix ]]; then skipTest "no store-resident nix to bind into the sandbox"; fi

# Ask the system nix about the real store, not the test one: the framework points every
# nix in $PATH at $TEST_ROOT's store, which knows nothing about /nix/store.
sysNixRoot=${sysNix%/bin/nix}

# Every one of these has to be cleared, and each was a separate failure getting here:
# the store/state dirs point at $TEST_ROOT, LD_LIBRARY_PATH would make the system nix
# load the libraries under test, and the daemon socket path points at the test's daemon.
realStoreQuery() {
  env -u NIX_STORE_DIR -u NIX_STATE_DIR -u NIX_LOG_DIR -u NIX_CONF_DIR \
    -u LD_LIBRARY_PATH -u NIX_DAEMON_SOCKET_PATH NIX_REMOTE=daemon \
    "$sysNixRoot/bin/nix-store" --query --requisites "$1" | tr '\n' ' '
}

nixClosure=$(realStoreQuery "$sysNixRoot")
if [[ -z $nixClosure ]]; then skipTest "cannot enumerate the system nix closure"; fi

# Everything the builder needs on top of nix: its shell and its PATH. Read them out of
# the generated config.nix rather than guessing from $SHELL, which is the *test's* shell
# and not necessarily the one mkDerivation uses.
configNix=$_NIX_TEST_BUILD_DIR/config.nix
builderShell=$(sed -n 's/^  shell = "\(.*\)";$/\1/p' "$configNix")
builderPath=$(sed -n 's/^  path = "\(.*\)";$/\1/p' "$configNix")
if [[ -z $builderShell || -z $builderPath ]]; then skipTest "cannot read shell/path from config.nix"; fi

sandboxPaths="$nixClosure $(realStoreQuery "$builderShell") $(realStoreQuery "$builderPath")"

NIX_BIN_DIR=$(dirname "$sysNix") \
  nix --extra-experimental-features 'nix-command recursive-nix' \
  build -o "$TEST_ROOT"/result-recursive-sandbox -L --impure \
  --option sandbox true \
  --option sandbox-paths "$sandboxPaths" \
  --file ./recursive-sandbox.nix

[[ $(cat "$TEST_ROOT"/result-recursive-sandbox/result) == ok ]]
