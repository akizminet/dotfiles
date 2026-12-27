{ config, lib, pkgs, akquick, hostSpec, ... }:

let
  pythonGio = pkgs.python3.withPackages (ps: [ ps.pygobject3 ]);
  nmOpenvpnSso = pkgs.runCommand "nm-openvpn-sso" {
    preferLocalBuild = true;
    allowSubstitutes = false;
    nativeBuildInputs = [ pkgs.makeBinaryWrapper ];
    passthru = {
      networkManagerPlugin = "VPN/nm-openvpn-sso-service.name";
    };
  } ''
    mkdir -p $out/bin $out/lib/NetworkManager/VPN $out/share/dbus-1/system.d

    install -m 0755 ${../openvpn-sso/nm-openvpn-sso-helper} $out/bin/.nm-openvpn-sso-helper-unwrapped
    install -m 0755 ${../openvpn-sso/nm-openvpn-sso-service} $out/bin/.nm-openvpn-sso-service-unwrapped
    install -m 0755 ${../openvpn-sso/nm-openvpn-sso-user-agent} $out/bin/.nm-openvpn-sso-user-agent-unwrapped

    sed -i "s|/usr/local/bin/nm-openvpn-sso-helper|$out/bin/nm-openvpn-sso-helper|g" \
      $out/bin/.nm-openvpn-sso-service-unwrapped

    for prog in nm-openvpn-sso-helper nm-openvpn-sso-service nm-openvpn-sso-user-agent; do
      sed -i "1s|^#!.*|#!${pythonGio}/bin/python3|" $out/bin/.$prog-unwrapped
      makeWrapper $out/bin/.$prog-unwrapped $out/bin/$prog \
        --prefix GI_TYPELIB_PATH : "${pkgs.glib.out}/lib/girepository-1.0:${pkgs.gobject-introspection}/lib/girepository-1.0" \
        --prefix PATH : "/run/wrappers/bin:/run/current-system/sw/bin:${pkgs.lib.makeBinPath [ pkgs.coreutils pkgs.openvpn pkgs.systemd pkgs.xdg-utils pkgs.glib ]}"
    done

    cat > $out/lib/NetworkManager/VPN/nm-openvpn-sso-service.name <<'EOF'
[VPN Connection]
name=openvpn-sso
service=org.freedesktop.NetworkManager.openvpn-sso
program=@out@/bin/nm-openvpn-sso-service
supports-multiple-connections=false

[libnm]
plugin=/etc/NetworkManager/VPN/libnm-vpn-plugin-openvpn-sso.so

[GNOME]
auth-dialog=@authDialog@
properties=libnm-openvpn-sso-properties
supports-external-ui-mode=true
supports-hints=true
EOF
    sed -i \
      -e "s|@out@|$out|g" \
      -e "s|@authDialog@|${pkgs.networkmanager-openvpn}/libexec/nm-openvpn-auth-dialog|g" \
      $out/lib/NetworkManager/VPN/nm-openvpn-sso-service.name

    install -m 0644 ${../openvpn-sso/org.freedesktop.NetworkManager.openvpn-sso.conf} \
      $out/share/dbus-1/system.d/org.freedesktop.NetworkManager.openvpn-sso.conf
  '';

  tailscaleBin = pkgs.writeShellScriptBin "tailscale" ''
    SOCKET="''${XDG_RUNTIME_DIR:-/run/user/$UID}/tailscale/tailscaled.sock"
    if [[ "$*" != *--socket* ]] && [ -S "$SOCKET" ]; then
      exec "${pkgs.tailscale}/bin/tailscale" --socket="$SOCKET" "$@"
    else
      exec "${pkgs.tailscale}/bin/tailscale" "$@"
    fi
  '';

  tailscaleWrapped = pkgs.symlinkJoin {
    name = "tailscale-wrapped";
    paths = [ tailscaleBin pkgs.tailscale ];
  };

  localHostsFile = "/etc/hosts.local";
  mergeHosts = pkgs.writeShellScript "merge-etc-hosts" ''
    set -euo pipefail
    base="${config.environment.etc."hosts.base".source}"
    local_file="${localHostsFile}"
    tmp="/etc/.hosts.tmp.$$"
    trap '${pkgs.coreutils}/bin/rm -f "$tmp"' EXIT

    {
      ${pkgs.coreutils}/bin/cat "$base"
      if [ -s "$local_file" ]; then
        printf '\n# --- %s ---\n' "$local_file"
        ${pkgs.coreutils}/bin/cat "$local_file"
        printf '\n'
      fi
    } > "$tmp"

    ${pkgs.coreutils}/bin/chmod 0644 "$tmp"
    if [ ! -L /etc/hosts ] && ${pkgs.diffutils}/bin/cmp -s "$tmp" /etc/hosts 2>/dev/null; then
      exit 0
    fi

    ${pkgs.coreutils}/bin/mv -f "$tmp" /etc/hosts

    if [ -d /run/systemd/system ] && ${config.systemd.package}/bin/systemctl is-active --quiet systemd-resolved.service 2>/dev/null; then
      ${config.systemd.package}/bin/systemctl reload --no-block systemd-resolved.service 2>/dev/null || true
    fi
  '';
in
{
  # Boot & Swap
  boot.loader.systemd-boot = {
    enable = true;
    configurationLimit = 5;
  };
  boot.loader.efi.canTouchEfiVariables = true;
  boot.kernelPackages = pkgs.linuxPackages_latest;
  zramSwap.enable = true;

  # Immutable-style /etc via composefs/erofs overlay with mutable upperdir (/.rw-etc/upper)
  system.etc.overlay.enable = true;
  system.etc.overlay.mutable = true;
  services.userborn.enable = true;
  environment.etc."machine-id" = lib.mkIf (hostSpec.machineId != null) {
    text = "${hostSpec.machineId}\n";
  };
  environment.etc."ssl/cert.pem".source = "${pkgs.cacert}/etc/ssl/certs/ca-bundle.crt";
  environment.etc."ssl/ca-bundle.pem".source = "${pkgs.cacert}/etc/ssl/certs/ca-bundle.crt";
  environment.etc."pki/tls/cacert.pem".source = "${pkgs.cacert}/etc/ssl/certs/ca-bundle.crt";
  environment.etc."pki/ca-trust/extracted/pem/tls-ca-bundle.pem".source = "${pkgs.cacert}/etc/ssl/certs/ca-bundle.crt";

  # Nix settings & nh helper
  nix.settings = {
    experimental-features = [ "nix-command" "flakes" ];
    trusted-users = [ "root" hostSpec.username ];
  };
  programs.nh = {
    enable = true;
    flake = hostSpec.dotfilesDir;
    clean = {
      enable = true;
      dates = "daily";
      extraArgs = "--keep 3";
    };
    package = pkgs.symlinkJoin {
      name = "nh-impure";
      paths = [ pkgs.nh ];
      meta.mainProgram = "nh";
      postBuild = ''
        rm -f $out/bin/nh
        cp ${pkgs.writeShellScript "nh" ''
          if [ "$1" = "os" ]; then
            case " $* " in
              *" -h "*|*" --help "*|*" --impure "*) exec ${pkgs.nh}/bin/nh "$@" ;;
              *" -- "*) exec ${pkgs.nh}/bin/nh "$@" --impure ;;
              *) exec ${pkgs.nh}/bin/nh "$@" -- --impure ;;
            esac
          fi
          exec ${pkgs.nh}/bin/nh "$@"
        ''} $out/bin/nh
      '';
    };
  };
  nixpkgs.config.allowUnfree = true;
  # Avoid pulling Sphinx/HTML doc derivations (e.g. python3-doc) that are often uncached on nixos-unstable-small.
  # Keep man pages and NixOS reference docs enabled.
  documentation.doc.enable = false;

  # Networking & Time
  networking.hostName = hostSpec.hostName;
  # Shared /etc/hosts entries across machines (per-machine declarative entries live in /etc/nixos/local-hosts.nix;
  # runtime extensions live in /etc/hosts.local and auto-merge into /etc/hosts without rebuild)
  networking.hosts = { };
  environment.etc."hosts.base".source = config.environment.etc.hosts.source;
  environment.etc.hosts.enable = lib.mkForce false;
  systemd.tmpfiles.rules = [
    "f ${localHostsFile} 0644 root root -"
  ];
  system.activationScripts.etcHostsMerge = lib.stringAfter [ "etc" ] ''
    ${mergeHosts}
  '';
  systemd.paths.etc-hosts-local-watch = {
    description = "Watch ${localHostsFile} for changes";
    wantedBy = [ "multi-user.target" ];
    pathConfig.PathChanged = localHostsFile;
  };
  systemd.services.etc-hosts-local-watch = {
    description = "Merge /etc/hosts.base and ${localHostsFile} into /etc/hosts";
    serviceConfig = {
      Type = "oneshot";
      ExecStart = mergeHosts;
    };
  };
  networking.networkmanager = {
    enable = true;
    plugins = [
      pkgs.networkmanager-openvpn
      nmOpenvpnSso
    ];
  };
  systemd.services.NetworkManager.restartTriggers = [ nmOpenvpnSso ];
  time.timeZone = "Asia/Ho_Chi_Minh";
  time.hardwareClockInLocalTime = lib.mkDefault false;

  # Hardware (auto-detect Intel VA-API when kvm-intel is present), Audio, Bluetooth & I2C
  hardware.graphics = {
    enable = true;
    extraPackages = lib.optionals (builtins.elem "kvm-intel" config.boot.kernelModules) (with pkgs; [
      intel-media-driver
      vpl-gpu-rt
    ]);
  };
  hardware.bluetooth.enable = true;
  hardware.i2c.enable = true;
  # Avoid Alder Lake-S i915 DC5/PSR HDMI wake lockups on external monitors
  boot.kernelParams = [
    "i915.enable_dc=0"
    "i915.enable_psr=0"
  ];

  services.pipewire = {
    enable = true;
    alsa.enable = true;
    alsa.support32Bit = true;
    pulse.enable = true;
    wireplumber.enable = true;
  };
  security.rtkit.enable = true;
  security.polkit.enable = true;

  # FHS & dynamic linker compatibility for external binaries (e.g. ~/opt/antigravity) & scripts
  services.envfs.enable = true;
  programs.nix-ld = {
    enable = true;
    libraries = with pkgs; [
      alsa-lib
      at-spi2-atk
      at-spi2-core
      atk
      cairo
      cups
      dbus
      expat
      fontconfig
      freetype
      gdk-pixbuf
      glib
      gtk3
      icu
      libdrm
      libgbm
      libglvnd
      libnotify
      libpulseaudio
      libuuid
      libxkbcommon
      libxml2
      mesa
      nspr
      nss
      openssl
      pango
      pipewire
      stdenv.cc.cc
      systemd
      vulkan-loader
      wayland
      libx11
      libxcomposite
      libxcursor
      libxdamage
      libxext
      libxfixes
      libxi
      libxrandr
      libxrender
      libxtst
      libxcb
      libxshmfence
      zlib
    ];
  };

  # System Services
  services.gvfs.enable = true;
  services.resolved.enable = true;
  services.gnome.gnome-keyring.enable = true;

  # Containers (Rootless Podman)
  virtualisation.podman = {
    enable = true;
    dockerCompat = true;
    defaultNetwork.settings.dns_enabled = true;
    autoPrune.enable = true;
  };
  systemd.user.sockets.podman.wantedBy = [ "sockets.target" ];

  # Core Wayland Session, Lock Screen (PAM) & Input Method
  programs.hyprland.enable = true;
  programs.hyprlock.enable = true;
  environment.localBinInPath = true;
  environment.sessionVariables = {
    NIXOS_OZONE_WL = "1";
    SSL_CERT_FILE = "/etc/ssl/certs/ca-certificates.crt";
    NIX_SSL_CERT_FILE = "/etc/ssl/certs/ca-bundle.crt";
    DOCKER_HOST = "unix:///run/user/1000/podman/podman.sock";
  };

  i18n.defaultLocale = "en_US.UTF-8";
  i18n.inputMethod = {
    enable = true;
    type = "fcitx5";
    fcitx5 = {
      waylandFrontend = true;
      addons = with pkgs; [
        kdePackages.fcitx5-unikey
        kdePackages.fcitx5-configtool
        fcitx5-gtk
      ];
    };
  };
  services.fcitx5-lotus = {
    enable = true;
    users = [ hostSpec.username ];
  };
  boot.kernelModules = [ "uinput" ];
  # Ensure udev applies 99-lotus.rules ACL to an already-loaded /dev/uinput on live switch
  systemd.services.fcitx5-lotus-uinput-acl = {
    description = "Apply udev ACL for fcitx5-lotus on /dev/uinput";
    after = [ "systemd-udevd.service" "systemd-modules-load.service" "userborn.service" ];
    before = [ "fcitx5-lotus-server@${hostSpec.username}.service" ];
    wantedBy = [ "fcitx5-lotus-server@${hostSpec.username}.service" ];
    serviceConfig = {
      Type = "oneshot";
      RemainAfterExit = true;
      ExecStart = "${config.systemd.package}/bin/udevadm trigger --action=change --subsystem-match=misc --sysname-match=uinput --settle";
    };
  };

  fonts = {
    # Do not enable fontDir.enable: it overrides programs.xwayland.defaultFontPath
    # and forces uncached xwayland source rebuilds (Wayland/GTK/Qt/Electron apps use fontconfig).
    packages = with pkgs; [
      nerd-fonts.monaspace
      noto-fonts
      noto-fonts-cjk-sans
      noto-fonts-color-emoji
      liberation_ttf
    ];
  };

  # Minimal base OS & session packages (user apps live in user-packages.nix)
  environment.systemPackages = with pkgs; [
    adwaita-icon-theme
    akquick.packages.${pkgs.stdenv.hostPlatform.system}.default
    brightnessctl
    foot
    git
    grim
    hypridle
    hyprland-guiutils
    hyprpaper
    hyprsunset
    ironbar
    libnotify
    openvpn
    polkit_gnome
    python3
    rofi
    satty
    slurp
    swaynotificationcenter
    tailscaleWrapped
    vim
    wl-clipboard
    zapret
  ];

  # User account matching UID/GID (1000:1000)
  users.groups.${hostSpec.username}.gid = 1000;
  users.users.${hostSpec.username} = {
    isNormalUser = true;
    uid = 1000;
    group = hostSpec.username;
    description = hostSpec.username;
    extraGroups = [ "wheel" "networkmanager" "video" "audio" "kvm" "input" "i2c" ];
  } // (
    if hostSpec.hashedPasswordFile != null then {
      hashedPasswordFile = hostSpec.hashedPasswordFile;
    } else {
      initialPassword = "nixos";
    }
  );
  security.sudo.wheelNeedsPassword = false;

  system.stateVersion = "26.11";
}
