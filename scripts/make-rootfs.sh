#!/bin/sh
# Builds a tiny root directory from busybox, to use with `nexus run --rootfs`.
set -eu

target=${1:?usage: make-rootfs.sh DIRECTORY}
busybox=$(command -v busybox) || {
  echo "busybox is missing. On Ubuntu: sudo apt install busybox-static" >&2
  exit 1
}

mkdir -p "$target"/bin "$target"/dev "$target"/etc "$target"/proc "$target"/tmp "$target"/root
cp "$busybox" "$target"/bin/busybox
# A busybox that is not static needs its libraries as well.
ldd "$busybox" 2>/dev/null | grep -o '/[^ ]*' | while read -r library; do
  mkdir -p "$target$(dirname "$library")"
  cp "$library" "$target$library"
done || true
for tool in $("$busybox" --list); do
  [ "$tool" = busybox ] || ln -sf busybox "$target/bin/$tool"
done
# Empty files on which the real devices are mounted later.
touch "$target"/dev/null "$target"/dev/zero "$target"/dev/urandom
echo tiny-linux > "$target"/etc/hostname
echo 'root:x:0:0:root:/root:/bin/sh' > "$target"/etc/passwd

echo "Created $target. Try it:"
echo "  sudo nexus run tiny --isolate --user root --rootfs $target -- /bin/sleep 1000"
echo "  sudo nexus enter tiny"
