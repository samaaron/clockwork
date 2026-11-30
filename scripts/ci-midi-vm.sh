#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
# Copyright (c) 2026 Sam Aaron
#
# Runs a command in a VM that has an ALSA sequencer, for the MIDI device cases (test/MidiTestPort.h).
#
# GitHub's Linux runners boot an Azure kernel (linux 7.0.0-1020-azure, x64 and arm64, on 30 Nov 2026), and Ubuntu
# builds no snd-seq module for its Azure kernels, so a job can't load one. Ubuntu's generic kernel ships snd-seq in
# its base linux-modules package, and Ubuntu's cloud images run the generic kernel. So this script:
#
#   1. downloads the Ubuntu cloud image for the runner's own release (VERSION_CODENAME in /etc/os-release);
#   2. boots it under QEMU, with the runner's filesystem shared read-only over 9p, and the current directory
#      shared read-write;
#   3. in the VM, loads snd-seq and runs the command chrooted into the runner's filesystem, in the current
#      directory, with CLOCKWORK_REQUIRE_MIDI=1. The command runs with the same libraries and files it was built
#      with; only the kernel is the VM's. With CLOCKWORK_REQUIRE_MIDI set, a MIDI device case that can't make its
#      port fails instead of skipping.
#
#   scripts/ci-midi-vm.sh build/test/clockwork_tests "[midi]"
#
# Exits with the command's exit status, or 2 if the VM never reported one (the console log is printed then).
# Uses KVM when /dev/kvm is usable, and QEMU's emulation otherwise, which is much slower.
# Needs: qemu-system-x86 (x64) or qemu-system-arm and qemu-efi-aarch64 (arm64), qemu-utils, cloud-image-utils.
set -euo pipefail

[ $# -ge 1 ] || { echo "usage: $0 <command> [arguments...]" >&2; exit 2; }

. /etc/os-release
release="$VERSION_CODENAME"
case "$(uname -m)" in
    x86_64)  arch=amd64; qemu=(qemu-system-x86_64 -machine q35) ;;
    aarch64) arch=arm64; qemu=(qemu-system-aarch64 -machine virt -bios /usr/share/qemu-efi-aarch64/QEMU_EFI.fd) ;;
    *) echo "ci-midi-vm: no VM set up for $(uname -m)" >&2; exit 2 ;;
esac
if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
    qemu+=(-accel kvm -cpu host); limit=15m; echo "ci-midi-vm: KVM"
else
    qemu+=(-accel tcg -cpu max); limit=60m; echo "ci-midi-vm: no usable /dev/kvm, so QEMU emulates the CPU (slow)"
fi

work="$(mktemp -d)"
mkdir -p "$work/out"
image="$work/$release-server-cloudimg-$arch.img"
echo "ci-midi-vm: Ubuntu $release cloud image ($arch)"
curl -fsSL --retry 3 -o "$image" "https://cloud-images.ubuntu.com/$release/current/$release-server-cloudimg-$arch.img"
qemu-img create -q -f qcow2 -F qcow2 -b "$image" "$work/disk.qcow2" 20G

# What the VM runs, as root, from cloud-init. Its output and exit status go back through the "out" share.
printf '%q ' "$@" > "$work/out/command"
cat > "$work/out/run.sh" <<EOF
#!/bin/sh
out=/run/out
# a subshell, so set -e stops the steps and not this script: the status is written and the VM powers off either way
(
    set -ex
    uname -r
    modprobe snd-seq
    chmod a+rw /dev/snd/seq
    ls -l /dev/snd/seq
    mkdir -p /run/host
    mount -t 9p -o trans=virtio,version=9p2000.L,msize=262144,ro host /run/host
    for d in dev proc sys; do mount --rbind /\$d /run/host/\$d; done
    mount -t tmpfs tmpfs /run/host/tmp
    mount -t 9p -o trans=virtio,version=9p2000.L,msize=262144 work /run/host$(printf '%q' "$PWD")
    set +x
    chroot /run/host /bin/sh -c "cd $(printf '%q' "$PWD") && CLOCKWORK_REQUIRE_MIDI=1 exec \$(cat \$out/command)"
) > \$out/log 2>&1
echo \$? > \$out/status
sync
poweroff -f
EOF
cat > "$work/user-data" <<'EOF'
#cloud-config
runcmd:
  - [sh, -c, "mkdir -p /run/out && mount -t 9p -o trans=virtio,version=9p2000.L out /run/out && sh /run/out/run.sh"]
EOF
cloud-localds "$work/seed.iso" "$work/user-data"

echo "ci-midi-vm: booting; the command's output follows when the VM is done"
status=0
timeout "$limit" "${qemu[@]}" -m 2048 -smp 2 -nographic -no-reboot \
    -drive file="$work/disk.qcow2",if=virtio \
    -drive file="$work/seed.iso",if=virtio,format=raw \
    -virtfs local,path=/,mount_tag=host,security_model=none,readonly=on,multidevs=remap \
    -virtfs local,path="$PWD",mount_tag=work,security_model=none,multidevs=remap \
    -virtfs local,path="$work/out",mount_tag=out,security_model=none \
    -nic user > "$work/console.log" 2>&1 || status=$?

if [ ! -f "$work/out/status" ]; then
    echo "ci-midi-vm: the VM reported no result (qemu exit $status); the end of its console:" >&2
    tail -n 80 "$work/console.log" >&2
    exit 2
fi
cat "$work/out/log"
exit "$(cat "$work/out/status")"
