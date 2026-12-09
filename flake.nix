{
  description = "pw-airplay: AirPlay 2 output for PipeWire (cliairplay backend)";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
  };

  outputs = { self, nixpkgs }:
    let
      systems = [ "x86_64-linux" "aarch64-linux" ];
      forAllSystems = nixpkgs.lib.genAttrs systems;
    in {
      packages = forAllSystems (system:
        let
          pkgs = nixpkgs.legacyPackages.${system};
          airplay-cli = pkgs.callPackage ./nix/airplay-cli.nix { };
          pw-airplayd = pkgs.callPackage ./nix/pw-airplayd.nix {
            src = self;
            inherit airplay-cli;
          };
        in {
          inherit airplay-cli pw-airplayd;
          default = pw-airplayd;
        });

      # System-wide: cliairplay --ptp-daemon (airptpd.service) + firewall ports.
      nixosModules.default = import ./nix/module-nixos.nix self;
      nixosModules.pw-airplay = self.nixosModules.default;

      # Per-user: pw-airplay.service, configuration, PipeWire RAOP drop-in.
      homeModules.default = import ./nix/module-home.nix self;
      homeModules.pw-airplay = self.homeModules.default;

      devShells = forAllSystems (system:
        let
          pkgs = nixpkgs.legacyPackages.${system};
        in {
          default = pkgs.mkShell {
            inputsFrom = [ self.packages.${system}.pw-airplayd ];
            packages = [
              (pkgs.python3.withPackages (ps: [ ps.pygobject3 ]))
              pkgs.gobject-introspection
              pkgs.glib
              pkgs.pipewire
              pkgs.wireplumber
            ];
          };
        });
    };
}
