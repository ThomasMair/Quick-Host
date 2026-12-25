#!/bin/sh
# Startet Quick Host in einer kleinen virtuellen Maschine mit Cortex-A76 und
# 16-KB-Speicherseiten wie auf dem Pi 5 und steckt dort echte USB-Geraete um.
# Aufruf: tests/test_usb.sh PFAD/ZU/quickhost
set -eu
program=$(realpath "$1"); here=$(dirname "$(realpath "$0")")
work=$(mktemp -d); cd "$work"

docker run --rm -v "$work:/out" -w /out debian:trixie sh -c '
  apt-get update -qq
  name=$(apt-cache depends linux-image-arm64-16k | sed -n "s/.*Depends: \(linux-image-[0-9].*\)/\1/p" | head -1)
  apt-get download -qq "$name" 2>/dev/null
  dpkg-deb -x linux-image-*.deb kernel && chmod -R a+rwX .'
kernel=$(ls kernel/boot/vmlinuz-*); version=${kernel#kernel/boot/vmlinuz-}
echo "Kernel $version"
[ -d kernel/lib/modules ] || { mkdir -p kernel/lib; cp -r kernel/usr/lib/modules kernel/lib/; }
find kernel/lib/modules -name '*.ko.xz' -print0 | xargs -0 -P4 -n50 xz -d
/sbin/depmod -b "$work/kernel" "$version"

root=$work/root
mkdir -p root/bin root/sbin root/proc root/sys root/dev root/run/quickhost root/lib/modules/"$version"
cp /bin/busybox root/bin/busybox
cp "$program" root/quickhost; chmod 755 root/quickhost
for m in xhci_pci usb_storage uas sd_mod virtio_net virtio_pci virtio_scsi exfat vfat ntfs3 ext4 nls_cp437 nls_iso8859-1 nls_utf8 nls_ascii; do
  /sbin/modprobe -d "$work/kernel" -S "$version" --show-depends "$m" 2>/dev/null | sed -n 's/^insmod \([^ ]*\).*/\1/p'
done | sort -u | while read -r file; do
  target=root/lib/modules/$version/${file#*"$version"/}
  mkdir -p "$(dirname "$target")"; cp "$file" "$target"
done
cp kernel/lib/modules/"$version"/modules.builtin* kernel/lib/modules/"$version"/modules.order root/lib/modules/"$version"/ 2>/dev/null || true
/sbin/depmod -b "$root" "$version" 2>/dev/null

cat > root/init <<'INIT'
#!/bin/busybox sh
/bin/busybox --install -s /bin
ln -s /bin/busybox /sbin/modprobe
export PATH=/bin:/sbin
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
for m in virtio_pci virtio_net virtio_scsi xhci_pci usb_storage uas sd_mod; do modprobe $m; done
sleep 1
ip link set lo up; ip link set eth0 up; ip addr add 10.0.2.15/24 dev eth0
echo "Seitengroesse $(getconf PAGESIZE 2>/dev/null)"
DOMAIN=maschinenbau-mair.de PASSWORD=usb /quickhost
echo "Quick Host beendet: $?"; poweroff -f
INIT
chmod 755 root/init
(cd root && find . | cpio -o -H newc --quiet) > initrd

truncate -s 700M stick.img; mkfs.exfat -q -L STICK stick.img
truncate -s 300M fat.img
echo 'start=2048, type=c' | /sbin/sfdisk -q fat.img
mkfs.vfat -F 32 -n PARTITION --offset 2048 fat.img $((298 * 1024)) >/dev/null
truncate -s 100M intern.img; mkfs.ext4 -q -L INTERN intern.img

qemu-system-aarch64 -M virt -cpu cortex-a76 -smp 4 -m 1024 -nographic -no-reboot \
  -kernel "$kernel" -initrd initrd -append 'console=ttyAMA0 quiet panic=-1' \
  -device qemu-xhci,id=xhci -netdev user,id=n,hostfwd=tcp:127.0.0.1:8091-:8090 \
  -device virtio-net-pci,netdev=n \
  -device virtio-scsi-pci -drive if=none,id=intern,format=raw,file=intern.img -device scsi-hd,drive=intern \
  -qmp unix:qmp,server,nowait < /dev/null > konsole.txt 2>&1 &
vm=$!
trap 'kill $vm 2>/dev/null || true' EXIT
if ! python3 -u "$here/test_usb.py" "$work"; then
  tail -40 konsole.txt
  exit 1
fi
