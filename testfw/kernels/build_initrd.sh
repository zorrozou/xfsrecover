#!/bin/bash
# Build a busybox initramfs for kernel <ver> containing its xfs module and
# dependencies.  The guest init mounts /dev/vda (XFS) and runs the action
# given on the kernel command line (xr_action=...), then powers off.
#   build_initrd.sh <kern-dir> <ver>      -> <kern-dir>/<ver>/{vmlinuz,initrd}
set -eu
K=$1; V=$2; D=$K/$V
rm -rf "$D" && mkdir -p "$D/x" "$D/root"/{bin,dev,proc,sys,mnt,lib/modules}
dpkg-deb -x "$K"/linux-image-unsigned-$V-generic_*.deb "$D/x"
dpkg-deb -x "$K"/linux-modules-$V-generic_*.deb "$D/x"
cp "$D/x/boot/vmlinuz-$V-generic" "$D/vmlinuz"
M=$D/x/lib/modules/$V-generic
[ -d "$M" ] || M=$D/x/usr/lib/modules/$V-generic
[ -d "$D/x/lib/modules" ] || { mkdir -p "$D/x/lib"; ln -s ../usr/lib/modules "$D/x/lib/modules"; }
depmod -b "$D/x" "$V-generic"
# xfs and its dependency chain, in load order
mods=$(modprobe -d "$D/x" -S "$V-generic" --show-depends xfs 2>/dev/null | awk '/^insmod/ {print $2}')
mods="$mods $(modprobe -d "$D/x" -S "$V-generic" --show-depends virtio_blk 2>/dev/null | awk '/^insmod/ {print $2}')"
: > "$D/root/modlist"
for m in $mods; do
	b=$(basename "$m")
	case $b in *.zst) zstd -qd "$m" -o "$D/root/lib/modules/${b%.zst}"; b=${b%.zst};;
	           *) cp "$m" "$D/root/lib/modules/";; esac
	echo "$b" >> "$D/root/modlist"
done
cp /usr/bin/busybox "$D/root/bin/"
cat > "$D/root/init" <<'INIT'
#!/bin/busybox sh
/bin/busybox --install -s /bin
mount -t proc p /proc; mount -t sys s /sys; mount -t devtmpfs d /dev
for m in $(cat /modlist); do insmod /lib/modules/$m 2>/dev/null; done
action=$(sed -n 's/.*xr_action=\([^ ]*\).*/\1/p' /proc/cmdline)
echo "XR: kernel $(uname -r) action $action"
sleep 1
mount -t xfs /dev/vda /mnt || { echo "XR: MOUNT FAILED"; poweroff -f; }
case $action in
rm_umount)  rm -rf /mnt/tree; sync; sleep 20; umount /mnt ;;
rm_crash)   rm -rf /mnt/tree; sync; echo b > /proc/sysrq-trigger ;;
rm_remount) rm -rf /mnt/tree; umount /mnt; mount -t xfs /dev/vda /mnt; sleep 10; umount /mnt ;;
trunc_umount) for f in /mnt/tree/*/*; do : > "$f"; done; sync; sleep 20; umount /mnt ;;
esac
echo "XR: DONE"
sync; poweroff -f
INIT
chmod +x "$D/root/init"
(cd "$D/root" && find . | cpio -o -H newc 2>/dev/null | gzip -1) > "$D/initrd"
rm -rf "$D/x"
echo "built $D ($(wc -l < "$D/root/modlist") modules)"
