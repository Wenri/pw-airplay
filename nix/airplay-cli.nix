{ airplay-cli
, fetchFromGitHub
}:

let
  rev = "b875b7e821cfefdac5b05f103f106de7bad76071";
  baseVersion = "0.5.24";
  commitDate = "2026-12-07";
  shortRev = builtins.substring 0 7 rev;
in
airplay-cli.overrideAttrs (old: {
  version = "${baseVersion}-unstable-${commitDate}";
  src = fetchFromGitHub {
    owner = "music-assistant";
    repo = "airplay-cli";
    inherit rev;
    fetchSubmodules = true;
    hash = "sha256-5UGnhxK9Xkw5g5EeOubH1R6/uynPlf/dI0eLhi9byaY=";
  };
  makeFlags = (old.makeFlags or [ ]) ++ [
    "VERSION=${baseVersion}-g${shortRev}"
  ];
  doInstallCheck = true;
  installCheckPhase = ''
    runHook preInstallCheck
    $out/bin/cliairplay --check | grep -F "cliairplay v${baseVersion}-g${shortRev} check"
    runHook postInstallCheck
  '';
})
