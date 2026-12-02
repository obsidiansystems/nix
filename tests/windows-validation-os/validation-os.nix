# Machinery for running Nix in a Windows ValidationOS VM, the Windows
# counterpart of the NixOS test driver: a free (but unfree-licensed),
# minimal Windows image from Microsoft, booted under QEMU, and driven over
# SSH.
#
# https://learn.microsoft.com/en-us/windows-hardware/manufacture/desktop/validation-os-overview
{
  lib,
  fetchurl,
  writeText,
  writeShellScriptBin,
  runCommand,
  qemu,
  p7zip,
  libguestfs-with-appliance,
  chntpw,
  openssh,
  OVMF,
  qemu-common,

  # DLLs copied next to the Windows executables under test, so that the
  # Windows DLL loader finds them first.
  extraDlls ? [ ],
}:

let
  efiFirmware = OVMF.fd.firmware;

  qemuBin = qemu-common.qemuBinary qemu;

  sshArgs = lib.concatStringsSep " " [
    "-o WarnWeakCrypto=no"
    "-o StrictHostKeyChecking=no"
    "-o UserKnownHostsFile=/dev/null"
    "-o IdentitiesOnly=yes"
    "-i ${./test-windows-key}"
  ];

  # Copy `bin` of `pkg` to `dest`, dereferencing symlinks, since DLLs are
  # symlinks into the Nix store; then add `extraDlls`.
  stageBin =
    pkg: dest:
    ''
      cp -rL --no-preserve=mode ${pkg}/bin ${dest}
    ''
    + lib.concatMapStrings (dll: ''
      cp -L ${dll}/bin/*.dll ${dest}/
    '') extraDlls;

  validationIso = fetchurl {
    url = "https://software-static.download.prss.microsoft.com/dbazure/998969d5-f34g-4e03-ac9d-1f9786c66749/26100.7705.260126-1049.ge_release_svc_prod3_amd64fre_en-us_VALIDATIONOS.iso";
    hash = "sha256-4jE5BuZewoLeTcOU6uqR7261DQJtQDR7t6QTbW/VXyQ=";
    meta.license = lib.licenses.unfree;
  };

  # Run once at boot, by the Winlogon shell set in `Winlogon.reg`: turn off
  # the firewall, so the forwarded SSH port is reachable, and authorize the
  # test key.
  startupScript = writeText "startnet.valos.cmd" ''
    @ECHO OFF
    IF NOT DEFINED StartupRun (
      netsh.exe advfirewall set allprofiles state off
      echo ${lib.removeSuffix "\n" (builtins.readFile ./test-windows-key.pub)} > C:\ProgramData\ssh\administrators_authorized_keys
      SET StartupRun=1
    )
  '';

  # The ValidationOS disk image, extracted from the ISO and configured
  # offline with guestfish and chntpw, so no VM runs to build it.
  #
  # `reged` exits with 2 on a successful write, hence `|| true`.
  vhdx =
    runCommand "ValidationOS.vhdx"
      {
        nativeBuildInputs = [
          p7zip
          libguestfs-with-appliance
          chntpw
        ];
        meta.license = lib.licenses.unfree;
      }
      ''
        7z x ${validationIso} ValidationOS.vhdx
        mv ValidationOS.vhdx $out

        export HOME=$(mktemp -d)
        guestfish -a $out -m /dev/sda4 upload ${startupScript} /Windows/System32/startnet.valos.cmd
        guestfish -a $out -m /dev/sda4 download /Windows/System32/config/SOFTWARE SOFTWARE
        echo "y" | reged -I SOFTWARE "HKEY_LOCAL_MACHINE\SOFTWARE" ${./Winlogon.reg} || true
        guestfish -a $out -m /dev/sda4 upload SOFTWARE /Windows/System32/config/SOFTWARE
      '';

  # Copy the image, boot it in the background, and wait for SSH, leaving
  # `$SSH`, `$SCP` and `$QEMU_PID` set. Expects `$QEMU_OPTS` in the
  # environment. Guest port 22 is forwarded to host port 2222.
  boot = ''
    cp ${vhdx} ValidationOS.vhdx
    chmod u+w ValidationOS.vhdx

    ${qemuBin} \
      -m 512 \
      -netdev user,id=net0,hostfwd=tcp::2222-:22 \
      -device e1000e,netdev=net0 \
      -drive if=pflash,format=raw,unit=0,readonly=on,file=${efiFirmware} \
      -hda ValidationOS.vhdx \
      $QEMU_OPTS &
    QEMU_PID=$!

    SSH="${openssh}/bin/ssh ${sshArgs} -p 2222 Administrator@127.0.0.1"
    SCP="${openssh}/bin/scp ${sshArgs} -P 2222"

    echo "Waiting for SSH..."
    for i in $(seq 1 30); do
      if $SSH -o ConnectTimeout=1 -n >/dev/null 2>&1; then
        echo "SSH is up"
        break
      fi
      sleep 1
    done
    if [ "$i" -eq 30 ]; then
      echo "SSH never came up" >&2
      kill $QEMU_PID || true
      exit 1
    fi
  '';

  # Upload `nix-cli` to `C:\nix\bin`.
  uploadNix =
    nix-cli:
    ''
      STAGING=$(mktemp -d)
    ''
    + stageBin nix-cli "$STAGING/bin"
    + ''
      $SSH -n "mkdir C:\\nix" 2>/dev/null || true
      $SCP -r "$STAGING/bin" Administrator@127.0.0.1:C:/nix/bin
      rm -rf "$STAGING"
    '';

in
rec {
  inherit vhdx;

  # Boot ValidationOS, and run `script` against it in a derivation. The
  # script writes its log to `$out`; the result is checked separately, by
  # `checkLog`, so a failing run still leaves its log to look at.
  #
  # Not `-nographic`, which puts the serial console on stdio, and makes
  # the build's stdout non-blocking, so later writes to it can fail with
  # `EAGAIN`.
  runInVM =
    name: script:
    runCommand name
      {
        QEMU_OPTS = "-display none";
        requiredSystemFeatures = [ "kvm" ];
      }
      (
        boot
        + ''
          set -x
        ''
        + script
        + ''
          kill $QEMU_PID || true
          set +x
        ''
      );

  # Succeed when the log of a `runInVM` derivation has a line matching
  # `pattern` (an extended regex), and otherwise show the log and fail. The
  # log's lines end in CRLF, coming from Windows.
  checkLog =
    name: log: pattern:
    runCommand name { } ''
      if tr -d '\r' < ${log} | grep -qE '${pattern}'; then
        touch $out
      else
        cat ${log}
        exit 1
      fi
    '';

  # Build `drvFile`, a Nix file evaluating to a derivation, with `nix-cli`
  # in the VM. `stdout`, the built paths, is kept apart from the `--debug`
  # logging on stderr, so they don't run together, and each path is then
  # appended to the log on its own `OUT=` line. `tee` lets the log stream.
  nixBuild =
    name:
    { nix-cli, drvFile }:
    runInVM name (
      uploadNix nix-cli
      + ''
        $SCP ${drvFile} Administrator@127.0.0.1:C:/nix/test.nix
        exec 3> stdout
        $SSH -n "cd C:\\nix && bin\\nix.exe --debug build -f test.nix --print-out-paths --no-link -L --extra-experimental-features nix-command" 2>&1 >&3 3>&- | tee $out >&2 || true
        exec 3>&-
        sed 's/^/OUT=/' stdout | tee -a $out
      ''
    );

  # Run one of Nix's cross-built unit test executables, e.g.
  # `nix-util-tests`, with its test data, appending the exit code to the
  # log on an `EXIT=` line. The default shell of OpenSSH on Windows is
  # `cmd.exe`.
  unitTests =
    { tests, data }:
    runInVM "${tests.pname}-windows-validation-os" (
      ''
        STAGING=$(mktemp -d)
      ''
      + stageBin tests "$STAGING/bin"
      + ''
        cp -rL --no-preserve=mode ${data} "$STAGING/data"
        $SSH -n "mkdir C:\\tests" 2>/dev/null || true
        $SCP -r "$STAGING/bin" Administrator@127.0.0.1:C:/tests/bin
        $SCP -r "$STAGING/data" Administrator@127.0.0.1:C:/tests/data
        rm -rf "$STAGING"

        exitCode=0
        $SSH -n "mkdir C:\\tests\\home && set \"HOME=C:\\tests\\home\"&& set \"_NIX_TEST_UNIT_DATA=C:\\tests\\data\"&& C:\\tests\\bin\\${tests.pname}.exe" 2>&1 | tee $out || exitCode=''${PIPESTATUS[0]}
        echo "EXIT=$exitCode" | tee -a $out
      ''
    );

  # Boot ValidationOS in a window, with `nix-cli` uploaded to
  # `C:\nix\bin`, for poking at by hand: the counterpart of a NixOS test's
  # `driverInteractive`. Runs in the directory given as its argument, or
  # the current one.
  interactive =
    nix-cli:
    writeShellScriptBin "windows-validation-os-interactive" (
      ''
        set -euo pipefail
        mkdir -p "''${1:-.}"
        cd "''${1:-.}"
        export QEMU_OPTS=""
      ''
      + boot
      + ''
        trap "kill $QEMU_PID 2>/dev/null || true" EXIT
      ''
      + uploadNix nix-cli
      + ''
        echo "Nix is in C:\\nix\\bin. SSH in with:"
        echo "  $SSH"
        wait $QEMU_PID
      ''
    );
}
