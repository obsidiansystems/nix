# Tests of Nix on Windows, run in a Windows ValidationOS VM, much as
# `tests/nixos` runs tests in NixOS VMs. See `validation-os.nix`.
{
  lib,
  nixpkgs,
  system,
  # Nix cross-built for Windows.
  nixComponents,
}:

let
  # The ValidationOS ISO, and the disk image made from it, are the only
  # unfree things needed, so allow just them.
  pkgs = import nixpkgs {
    inherit system;
    config.allowUnfreePredicate =
      pkg:
      let
        name = pkg.name or "";
      in
      lib.hasSuffix "_VALIDATIONOS.iso" name || name == "ValidationOS.vhdx";
  };

  # ValidationOS lacks `shell32.dll`, which Nix needs for
  # `SHGetKnownFolderPath`; this stands in for it.
  stub-shell32 = nixComponents._pkgs.callPackage ./stub-shell32 { };

  vm = pkgs.callPackage ./validation-os.nix {
    qemu-common = import (nixpkgs + "/nixos/lib/qemu-common.nix") {
      inherit (pkgs) lib stdenv;
    };
    extraDlls = [ stub-shell32 ];
  };

  # Some unit test data is shared with the functional tests, symlinked from
  # `tests/functional/derivation`, as in the unit tests' `passthru.tests.run`.
  unitTests =
    name: dataDir:
    let
      src = lib.fileset.toSource {
        root = ../..;
        fileset = lib.fileset.unions [
          ../../src/${dataDir}/data
          ../../tests/functional/derivation
        ];
      };
    in
    vm.checkLog "${name}-windows-validation-os-check" (vm.unitTests {
      tests = nixComponents.${name};
      data = "${src}/src/${dataDir}/data";
    }) "^EXIT=0$";

in
{
  inherit stub-shell32;

  # Build a derivation whose builder is `cmd.exe`.
  nix-build =
    vm.checkLog "nix-build-windows-validation-os-check" (vm.nixBuild "nix-build-windows-validation-os" {
      inherit (nixComponents) nix-cli;
      drvFile = ./hello.nix;
    }) "^OUT=.*[0-9a-z]{32}-hello$"
    // {
      driverInteractive = vm.interactive nixComponents.nix-cli;
    };

  nix-util-tests = unitTests "nix-util-tests" "libutil-tests";
  nix-store-tests = unitTests "nix-store-tests" "libstore-tests";
}
