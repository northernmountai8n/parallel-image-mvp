#!/bin/sh
set -eu
src=$1
port=$2
cache=$3
root=$(mktemp -d /tmp/tileos-demo.XXXXXXXX)
if [ "$cache" != "-" ]; then
    mount -t tmpfs -o size=1300m,exec tmpfs "$root"
    mkdir -p "$root/etc/apk" "$root/proc" "$root/project"
    cp -r /etc/apk/keys "$root/etc/apk/"
    apk --root "$root" --initdb --no-network --repositories-file /dev/null --repository "$cache" --no-cache add alpine-baselayout busybox g++ make cmake python3
    mount -t proc proc "$root/proc"
    for dev in null zero random urandom; do
        touch "$root/dev/$dev"
        mount --bind "/dev/$dev" "$root/dev/$dev"
    done
    cp -r "$src/web" "$src/src" "$src/third_party" "$src/CMakeLists.txt" "$root/project/"
    cd "$root/project"
    chroot "$root" /bin/sh -ec 'cd /project; cmake -S . -B build; cmake --build build -j 3; build/image_mvp --fs-init /demo.img 64'
    chroot "$root" /project/build/image_mvp --serve /demo.img "$port" --delay-ms 600 &
else
    cd "$src"
    cmake -S . -B "$root/build"
    cmake --build "$root/build" -j 3
    "$root/build/image_mvp" --fs-init "$root/demo.img" 64
    "$root/build/image_mvp" --serve "$root/demo.img" "$port" --delay-ms 600 &
fi
pid=$!
trap 'kill -TERM "$pid" 2>/dev/null || true; wait "$pid" || true' EXIT
cat >/dev/null
