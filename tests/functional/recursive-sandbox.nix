let
  config_nix = /. + "${builtins.getEnv "_NIX_TEST_BUILD_DIR"}/config.nix";
in
with import config_nix;

mkDerivation rec {
  name = "recursive-sandbox";
  SHELL = shell;

  requiredSystemFeatures = [ "recursive-nix" ];

  # A store path that exists outside and is deliberately NOT an input. String without
  # context on purpose.
  outsider = builtins.getEnv "outsider";

  buildCommand = ''
    mkdir $out
    export PATH=${builtins.getEnv "NIX_BIN_DIR"}:$PATH
    opts="--experimental-features nix-command"

    # Control. The sandbox is given only what nix and the shell need, so a path that was
    # not an input must be invisible. If this ever starts passing, the sandbox has been
    # widened and the assertion below stops proving anything.
    [[ ! -e $outsider ]]

    # Add a path from inside the build. RestrictedStore::addToStore calls
    # addDependency(), which bind-mounts the result into the mount namespace the daemon
    # captured before this process pivoted.
    echo made-inside > inside
    added=$(nix $opts store add-path ./inside --name inside)

    # THE POINT: read it. path-info and `ln -s` both succeed on a path that never became
    # visible in here; only reading the contents distinguishes "the bind landed in our
    # namespace, after pivot_root" from "addDependency returned success".
    [[ "$(cat $added)" = made-inside ]]

    echo ok > $out/result
  '';
}
