{
  lib,
  stdenv,
  fetchurl,
  autoPatchelfHook,
  addDriverRunpath,
  makeBinaryWrapper,
  copyDesktopItems,
  makeDesktopItem,
  python3,
  alsa-lib,
  at-spi2-core,
  cairo,
  cups,
  dbus,
  expat,
  fontconfig,
  freetype,
  gdk-pixbuf,
  glib,
  glibc,
  gtk3,
  gvfs,
  libdrm,
  libgbm,
  libglvnd,
  libnotify,
  libpulseaudio,
  libsecret,
  libx11,
  libxcb,
  libxcomposite,
  libxcursor,
  libxdamage,
  libxext,
  libxfixes,
  libxi,
  libxinerama,
  libxkbcommon,
  libxrandr,
  libxrender,
  libxshmfence,
  libxtst,
  mesa,
  nspr,
  nss,
  pango,
  pipewire,
  systemd,
  vulkan-loader,
  wayland,
  xdg-utils,
}:

let
  generated = builtins.fromJSON (builtins.readFile ./sources.json);
  system = stdenv.hostPlatform.system;
  source =
    generated.sources.${system}
      or (throw "antigravity-bin: unsupported system ${system}");
in
stdenv.mkDerivation (finalAttrs: {
  pname = "antigravity-bin";
  inherit (generated) version;

  src = fetchurl {
    name = "antigravity-bin-${generated.version}-${system}.tar.gz";
    inherit (source) url hash;
  };

  nativeBuildInputs = [
    autoPatchelfHook
    addDriverRunpath
    makeBinaryWrapper
    copyDesktopItems
    python3
  ];

  buildInputs = [
    alsa-lib
    at-spi2-core
    cairo
    cups
    dbus
    expat
    glib
    glibc
    gtk3
    libgbm
    libx11
    libxcb
    libxcomposite
    libxdamage
    libxext
    libxfixes
    libxkbcommon
    libxrandr
    nspr
    nss
    pango
    stdenv.cc.cc.lib
    systemd
  ];

  # Bake dlopen() libraries into ELF RUNPATH without leaking LD_LIBRARY_PATH to child processes.
  runtimeDependencies = [
    libglvnd
    mesa
    libdrm
    vulkan-loader
    wayland
    libpulseaudio
    pipewire
    libnotify
    libsecret
    systemd
    libxcursor
    libxi
    libxinerama
    libxrender
    libxshmfence
    libxtst
    fontconfig.lib
    freetype
    gdk-pixbuf
    gvfs
  ];

  dontConfigure = true;
  dontBuild = true;
  dontStrip = true;
  # Run autoPatchelf explicitly before addDriverRunpath in postFixup so
  # autoPatchelfPostFixup does not overwrite /run/opengl-driver/lib.
  dontAutoPatchelf = true;

  # Repackaged official upstream binary (not cached on cache.nixos.org).
  preferLocalBuild = true;
  allowSubstitutes = false;

  desktopItems = [
    (makeDesktopItem {
      name = "antigravity";
      desktopName = "Antigravity";
      comment = "Experience liftoff - Agentic Platform";
      exec = "antigravity-launcher %U";
      icon = "antigravity";
      terminal = false;
      categories = [ "Development" ];
      startupNotify = true;
      startupWMClass = "Antigravity";
      singleMainWindow = true;
      noDisplay = false;
    })
    (makeDesktopItem {
      name = "antigravity-app";
      desktopName = "Antigravity";
      comment = "Experience liftoff - Agentic Platform";
      exec = "antigravity-launcher %U";
      icon = "antigravity";
      terminal = false;
      categories = [ "Development" ];
      startupNotify = true;
      startupWMClass = "antigravity-app";
      singleMainWindow = true;
      noDisplay = true;
    })
  ];

  installPhase = ''
    runHook preInstall

    mkdir -p $out/libexec/antigravity $out/bin $out/share/pixmaps $out/share/icons/hicolor/512x512/apps
    cp -a . $out/libexec/antigravity/

    bin_name=""
    for candidate in antigravity-app antigravity; do
      if [ -f "$out/libexec/antigravity/$candidate" ]; then
        bin_name="$candidate"
        break
      fi
    done
    if [ -z "$bin_name" ]; then
      echo "antigravity-bin: could not find antigravity-app or antigravity binary" >&2
      exit 1
    fi

    for rel in "$bin_name" chrome-sandbox chrome_crashpad_handler resources/bin/language_server; do
      if [ -f "$out/libexec/antigravity/$rel" ]; then
        chmod +x "$out/libexec/antigravity/$rel"
      fi
    done

    python3 - "$out/libexec/antigravity/resources/app.asar" "$out/share/pixmaps/antigravity.png" <<'PY'
import json
import struct
import sys

asar_path, out_path = sys.argv[1], sys.argv[2]
with open(asar_path, "rb") as f:
    _, header_size, _, str_len = struct.unpack("<IIII", f.read(16))
    header = json.loads(f.read(str_len).decode("utf-8"))
    icon_info = header["files"]["icon.png"]
    data_base = 8 + header_size
    f.seek(data_base + int(icon_info["offset"]))
    icon_bytes = f.read(int(icon_info["size"]))
with open(out_path, "wb") as out:
    out.write(icon_bytes)
PY
    cp "$out/share/pixmaps/antigravity.png" "$out/share/icons/hicolor/512x512/apps/antigravity.png"

    makeWrapper "$out/libexec/antigravity/$bin_name" "$out/bin/antigravity" \
      --prefix PATH : "${lib.makeBinPath [ xdg-utils ]}"

    cat > "$out/bin/antigravity-launcher" <<EOF
#!/usr/bin/env bash
set -euo pipefail
if command -v swaymsg >/dev/null 2>&1 && [ -n "\''${WAYLAND_DISPLAY:-}" ]; then
  if swaymsg '[app_id="(?i)^antigravity(-app)?\$"] focus' >/dev/null 2>&1 || \
     swaymsg '[class="(?i)^antigravity(-app)?\$"] focus' >/dev/null 2>&1; then
    exit 0
  fi
fi
exec "$out/bin/antigravity" "\$@"
EOF
    chmod +x "$out/bin/antigravity-launcher"
    ln -s antigravity-launcher "$out/bin/antigravity-launcher.sh"

    install -m755 ${../scripts/restart-antigravity.sh} "$out/bin/restart-antigravity"
    ln -s restart-antigravity "$out/bin/restart-antigravity.sh"

    runHook postInstall
  '';

  postFixup = ''
    autoPatchelf -- "$out"
    for rel in antigravity-app antigravity libvulkan.so.1 libvk_swiftshader.so; do
      if [ -f "$out/libexec/antigravity/$rel" ]; then
        addDriverRunpath "$out/libexec/antigravity/$rel"
      fi
    done
  '';

  meta = {
    description = "Google Antigravity agentic desktop platform (official binary distribution)";
    homepage = "https://antigravity.google";
    license = lib.licenses.unfree;
    platforms = builtins.attrNames generated.sources;
    mainProgram = "antigravity";
  };
})
