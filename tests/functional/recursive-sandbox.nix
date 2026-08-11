let
  config_nix = /. + "${builtins.getEnv "_NIX_TEST_BUILD_DIR"}/config.nix";
in
with import config_nix;

mkDerivation rec {
  name = "recursive-sandbox";
  SHELL = shell;

  requiredSystemFeatures = [ "recursive-nix" ];

  # A store path that exists outside but is deliberately NOT an input, so it is not in
  # anything the sandbox binds up front. String without context on purpose.
  outsider = builtins.getEnv "outsider";

  buildCommand = ''
    mkdir $out
    export PATH=${builtins.getEnv "NIX_BIN_DIR"}:$PATH
    opts="--experimental-features nix-command"

    # Not an input, so it must not be reachable yet. This is the control: if it were
    # already visible, the assertion below would prove nothing.
    [[ ! -e $outsider ]]

    # Ask the recursive daemon to realise it. That is what calls addDependency(), which
    # bind-mounts the path into the mount namespace the daemon captured before this
    # process pivoted.
    nix $opts build --no-link $outsider

    # THE POINT: read it. `path-info` and `ln -s` succeed on a path that never became
    # visible in here, so only reading the contents distinguishes "the bind landed in
    # our namespace" from "addDependency returned success".
    [[ "$(cat $outsider)" = "made-outside" ]]

    echo ok > $out/result
  '';
}
