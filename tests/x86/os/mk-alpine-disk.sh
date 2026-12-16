#!/bin/sh
#
# Build an Alpine Linux guest disk for the Xvisor x86 PC guest
# (tests/x86/pc-guest.dts), with the console on the serial port.
#
#   partition 1: FAT16, Limine + Alpine kernel + Alpine initramfs
#   partition 2: ext4, Alpine root filesystem (/dev/vda2 in the guest)
#
# Needs no root: apk and the rootfs setup run as "root" in a user
# namespace (needs /etc/subuid and /etc/subgid entries for the user).
# Every package is verified against Alpine's signing keys; the keys come
# from the aports repository and apk.static itself is checked with them.
#
# Tools: curl, openssl, unshare, tar, mke2fs (>= 1.47, for -d <tarball>),
# mkfs.fat, mtools, sfdisk, limine.
#
# usage: mk-alpine-disk.sh <work-dir> [disk-size-MiB]
#        -> <work-dir>/alpine.disk, used as the second QEMU IDE disk
set -e

[ -n "$1" ] || { echo "usage: $0 <work-dir> [disk-size-MiB]" >&2; exit 1; }
mkdir -p "$1"
cd "$1"

SIZE=${2:-512}
REL=v3.20
MIRROR=https://dl-cdn.alpinelinux.org/alpine/$REL
KEYS=https://gitlab.alpinelinux.org/alpine/aports/-/raw/master/main/alpine-keys
BOOT_MB=32
CMDLINE="console=ttyS0,115200 nolapic noapic root=/dev/vda2 rootfstype=ext4 modules=virtio_pci,virtio_blk,ext4"

# 0. Alpine signing keys and a verified apk.static
if [ ! -d keys ]; then
	mkdir -p keys.tmp
	for id in 4a6a0840 5243ef4b 524d27bb 5261cecb 58199dcc 58cbb476 \
		  58e4f17d 5e69ca50 60ac2099 6165ee59 61666e3f 616a9724 \
		  616abc23 616ac3bc 616adfeb 616ae350 616db30d 66ba20fe; do
		k=alpine-devel@lists.alpinelinux.org-$id.rsa.pub
		curl -sfo keys.tmp/$k $KEYS/$k
	done
	mv keys.tmp keys
fi
if [ ! -x apktools/sbin/apk.static ]; then
	apk=$(curl -sf $MIRROR/main/x86_64/ |
	      grep -o 'apk-tools-static-[^"]*\.apk' | head -1)
	curl -sfo apk-tools-static.apk $MIRROR/main/x86_64/$apk
	mkdir -p apktools
	tar -C apktools -xzf apk-tools-static.apk 2>/dev/null || true
	sig=$(ls apktools/sbin/apk.static.SIGN.RSA.sha256.* | head -1)
	openssl dgst -sha256 -verify keys/${sig##*.sha256.} \
		-signature $sig apktools/sbin/apk.static
fi

# 1. Base system: OpenRC, the virt kernel and its own initramfs
if [ ! -e rootfs/boot/vmlinuz-virt ]; then
	rm -rf rootfs
	mkdir -p rootfs/etc/apk/keys
	cp keys/*.rsa.pub rootfs/etc/apk/keys/
	unshare --map-auto --map-root-user \
		./apktools/sbin/apk.static --root rootfs --initdb \
		--arch x86_64 --no-progress -X $MIRROR/main \
		-X $MIRROR/community -U add alpine-base linux-virt e2fsprogs
fi


# 2. Configure it for a headless guest on ttyS0
unshare --map-auto --map-root-user env -i PATH=/usr/sbin:/usr/bin:/sbin:/bin chroot rootfs /bin/sh -e <<EOF
printf '%s\n%s\n' $MIRROR/main $MIRROR/community > /etc/apk/repositories
echo xvisor-guest > /etc/hostname
printf '/dev/vda2\t/\text4\tdefaults,noatime\t0 1\n' > /etc/fstab

# No VGA/keyboard in the guest: one getty, on the serial port
sed -i -e '/^tty[0-9]::/d' /etc/inittab
grep -q '^ttyS0::' /etc/inittab || \
	echo 'ttyS0::respawn:/sbin/getty -L 115200 ttyS0 vt100' >> /etc/inittab
grep -qx ttyS0 /etc/securetty || echo ttyS0 >> /etc/securetty

# Root logs in without a password (test image)
passwd -d root >/dev/null

# The usual Alpine boot services (as alpine-make-rootfs enables them)
for s in devfs dmesg mdev hwdrivers; do rc-update add \$s sysinit; done
for s in modules sysctl hostname bootmisc syslog; do rc-update add \$s boot; done
for s in mount-ro killprocs savecache; do rc-update add \$s shutdown; done
EOF

# 3. Root filesystem image, ownership taken from the tarball
SECTORS=$(( SIZE * 2048 ))
ROOT_START=$(( 2048 + BOOT_MB * 2048 ))
ROOT_SECTORS=$(( SECTORS - ROOT_START ))
unshare --map-auto --map-root-user \
	tar -C rootfs --numeric-owner -cf rootfs.tar .
rm -f root.img
mke2fs -q -t ext4 -L alpine-root -d rootfs.tar root.img $(( ROOT_SECTORS / 2 ))k

# 4. Boot partition: Limine, kernel and Alpine's own initramfs
rm -f boot.img
mkfs.fat -C -F 16 -n GUEST_BOOT boot.img $(( BOOT_MB * 1024 )) >/dev/null
cat > limine.conf <<EOF
timeout: 1
default_entry: 1

/Alpine Linux $REL
    protocol: linux
    kernel_path: boot():/vmlinuz-virt
    module_path: boot():/initramfs-virt
    cmdline: $CMDLINE
EOF
mcopy -i boot.img /usr/share/limine/limine-bios.sys limine.conf \
	rootfs/boot/vmlinuz-virt rootfs/boot/initramfs-virt ::/

# 5. Assemble the disk: MBR + two partitions, then Limine's MBR code
rm -f alpine.disk
truncate -s ${SIZE}M alpine.disk
sfdisk -q alpine.disk <<EOF
start=2048, size=$(( BOOT_MB * 2048 )), type=e, bootable
start=$ROOT_START, type=83
EOF
dd if=boot.img of=alpine.disk bs=512 seek=2048 conv=notrunc status=none
dd if=root.img of=alpine.disk bs=512 seek=$ROOT_START conv=notrunc status=none
limine bios-install alpine.disk >/dev/null
rm -f boot.img root.img rootfs.tar
echo "alpine.disk ready ($SIZE MiB)"
