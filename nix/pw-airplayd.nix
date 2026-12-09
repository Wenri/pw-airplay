{ lib
, stdenv
, pkg-config
, pipewire
, curl
, avahi
, systemd
, airplay-cli
, src
}:

stdenv.mkDerivation {
  pname = "pw-airplayd";
  version = "0.2.0-unstable";

  inherit src;

  nativeBuildInputs = [ pkg-config ];
  buildInputs = [ pipewire curl avahi systemd ];

  makeFlags = [
    "CLIAIRPLAY_BIN=${lib.getExe airplay-cli}"
  ];

  enableParallelBuilding = true;

  installPhase = ''
    runHook preInstall
    make install PREFIX=$out CLIAIRPLAY_BIN=${lib.getExe airplay-cli}
    install -Dm644 README.md $out/share/doc/pw-airplay/README.md
    runHook postInstall
  '';

  meta = {
    description = "AirPlay 2 output for PipeWire powered by cliairplay";
    homepage = "https://github.com/Wenri/pw-airplay";
    license = lib.licenses.gpl2Plus;
    platforms = lib.platforms.linux;
    mainProgram = "pw-airplayd";
  };
}
