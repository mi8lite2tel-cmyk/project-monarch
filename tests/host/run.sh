#!/bin/sh
# Runs tests/host/test.c under monarch-host on a real ARM64 kernel in QEMU, with the user, the list
# of allowed calls and the ban on hard links that an Android app has.
# Usage: TEST_KERNEL=<vmlinuz for arm64> TEST_BUSYBOX=<static busybox for arm64> run.sh <work dir>
set -eu
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$1"; work=$(realpath "$1"); system=$work/system
rm -rf "$system"; root=$system/data/app/root
mkdir -p "$system/bin" "$system/proc" "$system/dev" "$system/sys" "$root/tmp" "$root/dev/shm" "$root/bin" "$root/lib" "$root/usr/bin" "$root/run"
"$here/../../host/build.sh" "$system/bin/monarch-host"
aarch64-linux-gnu-gcc -O1 -Wall -static -o "$system/bin/app" "$here/app.c"
aarch64-linux-gnu-gcc -O1 -Wall -pthread -o "$root/usr/bin/test" "$here/test.c" -lrt
libraries=$(dirname "$(aarch64-linux-gnu-gcc -print-file-name=libc.so.6)")
[ -e "$libraries/ld-linux-aarch64.so.1" ] || libraries=/usr/aarch64-linux-gnu/lib
cp -L "$libraries/ld-linux-aarch64.so.1" "$libraries/libc.so.6" "$root/lib/"
cp "$TEST_BUSYBOX" "$system/bin/busybox"; cp "$TEST_BUSYBOX" "$root/bin/busybox"
for f in sh cat; do ln -s busybox "$root/bin/$f"; done
cp "$here/allowed.txt" "$system/"
cat > "$system/init" <<'END'
#!/bin/busybox sh
/bin/busybox mount -t proc proc /proc
/bin/busybox mount -t sysfs sys /sys
/bin/busybox mount -t devtmpfs dev /dev
/bin/busybox chown -R 10234:10234 /data/app
/bin/busybox ifconfig lo 127.0.0.1 up
/bin/busybox chmod 0 /proc/net/tcp /proc/net/tcp6 /proc/net/udp  # SELinux hides them
cd /data/app
/bin/app 10234 /allowed.txt /bin/monarch-host /data/app/root /usr/bin/test main
echo "result $?"
/bin/busybox poweroff -f
END
chmod +x "$system/init"
(cd "$system" && find . | cpio -o -H newc --quiet) | gzip -1 > "$work/system.gz"
timeout 600 qemu-system-aarch64 -M virt -cpu cortex-a76 -smp 4 -m 1024 -nographic -net none -no-reboot -kernel "$TEST_KERNEL" \
  -initrd "$work/system.gz" -append "console=ttyAMA0 quiet panic=-1 rootfstype=ramfs" < /dev/null | tr -d '\r' > "$work/output"
cat "$work/output"
grep -qx "all checks passed" "$work/output" && grep -qx "result 0" "$work/output"
