{
  lib,
  stdenv,
  fetchurl,
  unzip,
  autoPatchelfHook,
  makeBinaryWrapper,
  installShellFiles,
  glibc,
  groff,
  less,
  testers,
}:

let
  generated = builtins.fromJSON (builtins.readFile ./sources.json);
  system = stdenv.hostPlatform.system;
  source =
    generated.sources.${system}
      or (throw "awscli2-bin: unsupported system ${system}");
in
stdenv.mkDerivation (finalAttrs: {
  pname = "awscli2-bin";
  inherit (generated) version;

  src = fetchurl {
    inherit (source) url hash;
  };

  nativeBuildInputs = [
    unzip
    autoPatchelfHook
    makeBinaryWrapper
    installShellFiles
  ];

  # Only glibc is external; libpython and all other shared libraries
  # are bundled inside aws/dist/.
  buildInputs = [
    glibc
  ];

  # PyInstaller stores its archive in the non-ALLOC `pydata` ELF section;
  # stripping removes it and breaks `aws` / `aws_completer`.
  dontStrip = true;

  # Repackaged official upstream binary (not cached on cache.nixos.org).
  preferLocalBuild = true;
  allowSubstitutes = false;

  installPhase = ''
    runHook preInstall

    mkdir -p $out/libexec/awscli2 $out/bin
    cp -r dist/. $out/libexec/awscli2/

    chmod +x $out/libexec/awscli2/aws $out/libexec/awscli2/aws_completer

    makeWrapper $out/libexec/awscli2/aws $out/bin/aws \
      --prefix PATH : ${lib.makeBinPath [ groff less ]}

    ln -s $out/libexec/awscli2/aws_completer $out/bin/aws_completer

    installShellCompletion --bash --name aws <(echo "complete -C '$out/bin/aws_completer' aws")
    installShellCompletion --zsh --name _aws <(cat <<EOF
#compdef aws
autoload -Uz bashcompinit && bashcompinit
complete -C '$out/bin/aws_completer' aws
EOF
    )

    runHook postInstall
  '';

  passthru.tests.version = testers.testVersion {
    package = finalAttrs.finalPackage;
    command = "aws --version";
  };

  meta = {
    description = "Unified tool to manage your AWS services (official binary distribution)";
    homepage = "https://aws.amazon.com/cli/";
    changelog = "https://github.com/aws/aws-cli/blob/${finalAttrs.version}/CHANGELOG.rst";
    license = lib.licenses.asl20;
    platforms = builtins.attrNames generated.sources;
    mainProgram = "aws";
  };
})
