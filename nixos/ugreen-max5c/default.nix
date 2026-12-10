{ stdenv, pkg-config, gtk4 }:

stdenv.mkDerivation {
  pname = "ugreen-max5c";
  version = "0.1.0";
  src = ./.;

  nativeBuildInputs = [ pkg-config ];
  buildInputs = [ gtk4 ];

  installPhase = ''
    runHook preInstall
    install -Dm755 ugreen-max5c "$out/bin/ugreen-max5c"
    runHook postInstall
  '';
}
