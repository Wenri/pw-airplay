self:
{ config, lib, pkgs, ... }:

let
  cfg = config.services.pw-airplay;
  defaultAirplayCli =
    if pkgs ? airplay-cli && lib.versionAtLeast (pkgs.airplay-cli.version or "0") "0.5.20"
    then pkgs.airplay-cli
    else self.packages.${pkgs.stdenv.hostPlatform.system}.airplay-cli;
in {
  options.services.pw-airplay = {
    enable = lib.mkEnableOption ''
      shared PTPv2 clock daemon (cliairplay --ptp-daemon) that AirPlay 2
      speakers synchronise to for multi-room and stereo-pair sync
    '';

    airplayCliPackage = lib.mkOption {
      type = lib.types.package;
      default = defaultAirplayCli;
      description = "airplay-cli package providing cliairplay (>= 0.5.20 with --ptp-daemon).";
    };

    openFirewall = lib.mkOption {
      type = lib.types.bool;
      default = true;
      description = "Open UDP ports 319 and 320 (PTPv2) so speakers can reach the PTP clock.";
    };
  };

  config = lib.mkIf cfg.enable {
    systemd.services.airptpd = {
      description = "Shared PTPv2 clock for AirPlay 2 senders (cliairplay --ptp-daemon)";
      wants = [ "network-online.target" ];
      after = [ "network.target" "network-online.target" ];
      wantedBy = [ "multi-user.target" ];
      serviceConfig = {
        ExecStartPre = "+${pkgs.coreutils}/bin/rm -f /dev/shm/cliairplay-ptp";
        ExecStart = "${lib.getExe cfg.airplayCliPackage} --ptp-daemon";
        DynamicUser = true;
        AmbientCapabilities = [ "CAP_NET_BIND_SERVICE" ];
        CapabilityBoundingSet = [ "CAP_NET_BIND_SERVICE" ];
        NoNewPrivileges = true;
        Restart = "on-failure";
      };
    };

    networking.firewall = lib.mkIf cfg.openFirewall {
      allowedUDPPorts = [ 319 320 ];
    };
  };
}
